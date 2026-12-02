# Filesystem-Free AI Inference on Raw NVMe and RAM

## A development research paper for XenevaOS, Raspberry Pi, and XR games

**Document type:** Architecture proposal and development/evaluation protocol.  
**Implementation status:** Proposed; not an implemented NVMe inference subsystem.  
**Evidence status:** Primary-source literature and repository inspection, plus explicitly derived sizing examples. No XenevaOS hardware throughput, token rate, energy saving, or native-headset compatibility is claimed.  
**Research and drafting assistance:** OpenAI ChatGPT; core-driver implementation and deployment require maintainer review under the [AI policy](../AIPolicy.md).

## Abstract

AI inference on a memory-constrained game or XR device is often limited by moving model parameters rather than by arithmetic alone. Removing a filesystem can simplify weight placement, remove a redundant caching/copying policy, and make transfers explicit. It does not turn NAND flash into processor-addressable RAM or make an ordinary NVMe controller execute a neural network.

This paper proposes a filesystem-free weight path for XenevaOS: an immutable, authenticated raw-block model image; an NVMe driver that transfers directly into pinned RAM; a bounded resident-weight arena and streaming-buffer ring; compute-ready quantization; and an asynchronous inference service isolated from rendering and tracking deadlines. The baseline uses an ARM64 CPU, with accelerator sharing permitted only when the board's drivers, DMA mappings, and synchronization support it. Small, frequently used models remain resident. Larger models stream only their nonresident tiles, using an offline execution layout and explicit prefetch.

The wireless XOR analogy is examined separately: packet network coding saves transmissions through receiver side information, while physical-layer computation needs specialized communication hardware. Binary neural networks, in-DRAM computation, and computational SSDs are related but distinct technologies. A commodity NVMe-plus-RAM implementation can reduce movement through compression, reuse, and direct DMA; moving the arithmetic into storage requires additional hardware.

The proposed evaluation separates filesystem bypass from copy avoidance, quantization, residency, and prefetch. Analytic bandwidth bounds show why storage-backed large-model decoding cannot be placed on an XR frame's critical path. The deliverable is an implementable research design, including storage layout, ownership rules, failure handling, development gates, and falsifiable acceptance criteria—not fabricated benchmark results.

**Keywords:** raw block storage; NVMe; ARM64; quantized inference; DMA; out-of-core models; memory hierarchy; XR; game AI; XenevaOS.

## 1. Problem, scope, and research questions

### 1.1 What should actually be removed?

Remove the filesystem from **model discovery, weight reads, and inference execution**. The inference path must not require filenames, directories, inodes, a filesystem mount, file-backed `mmap`, a VFS page cache, or a filesystem journal. The storage controller still exposes logical blocks and performs its own media management; raw host access does not bypass NAND error correction or the flash translation layer [S1].

The proposed AI-only kernel profile can link its drivers and inference service into its boot image, discover weights from a configured raw region, and operate without an in-kernel filesystem. Pre-kernel firmware loading is a separate boundary: a Raspberry Pi firmware boot path may still use firmware-defined boot media. A claim of “no filesystem anywhere, including firmware” would require a separately verified boot chain. The existing general-purpose XenevaOS profile can retain filesystems for unrelated applications; this research does not delete them or assume that removal has happened.

A raw image is not “no metadata.” It replaces general file allocation and naming with a small, fixed, model-specific description of tensors, quantization, and extents. Without that information, the kernel cannot safely determine which bytes belong to which tensor.

### 1.2 Target workloads

Game AI is not synonymous with a large language model. The first workloads should include a compact NPC policy, a perception/animation model, and an optional conversational decoder. Autoregressive token equations later in this paper apply to decoders; a policy or CNN uses bytes and latency **per inference**, not per token.

| Workload | Proposed placement | Scheduling requirement |
|---|---|---|
| Frequently evaluated NPC policy or animation controller | Entire model resident in RAM | Bounded task deadline; no weight I/O during its critical execution |
| Scene-specific perception or behavior model | Load before entering the scene; retain its working set | Admission and warm-up before use |
| NPC dialogue or background generation exceeding its RAM allowance | Resident core plus raw-NVMe streaming | Asynchronous responses with an explicit age/deadline limit |
| Head tracking, reprojection, or safety-critical control | Separate verified resident subsystem | Must not depend on a streamed dialogue model |

### 1.3 Research questions and falsifiable hypotheses

- **RQ1 — Software overhead:** Does raw-block access reduce CPU time or tail latency relative to a filesystem path with equivalent caching, request sizes, and destination buffers?
- **RQ2 — Useful traffic:** How much does offline quantization and packing reduce *transferred and consumed* bytes without unacceptable task-quality loss?
- **RQ3 — Capacity:** Can a bounded resident arena plus streaming run the selected model within the device's actual free RAM?
- **RQ4 — Interference:** Can the service meet its own latency goals without increasing missed game/XR deadlines beyond an agreed threshold?
- **RQ5 — Energy:** Does the complete system use fewer joules per useful inference, rather than merely drawing fewer watts while taking longer?

**H1 [INFERENCE]:** Raw access is most valuable when it removes measurable software work or duplicate buffering. With already-large, direct reads, NAND or PCIe may dominate and the raw-path speedup may be negligible.

**H2 [INFERENCE]:** Keeping a reused quantized working set resident will usually be more important than repeatedly reading it through a lower-overhead interface. This must be tested under the same total RAM budget, including framebuffer and game state.

**H3 [INFERENCE]:** Bounded prefetch can hide some storage latency, but cannot exceed the physical link's capacity or hide data-dependent misses indefinitely.

The proposed contribution is their integration into a small non-Linux kernel with explicit storage and scheduling contracts. It is not a claim that raw NVMe, DMA, or quantization is new.

## 2. The wireless XOR analogy: useful direction, different mechanisms

The original phone/tower example is not identified sufficiently to name a particular modem or standard. Two primary-source candidates explain the idea without asserting that the unidentified demonstration used either one.

### 2.1 Network coding saves transmissions through side information

In COPE, a relay can transmit `C = A XOR B`; a receiver that already has `A` recovers `B = C XOR A`. The savings arise because different receivers already know different packets [S4]. XOR is not a lossless compressor for two arbitrary unknown weight blocks.

A single NVMe reader needing both unknown blocks cannot reconstruct them from `A XOR B` alone. If RAM already contains `A`, an XOR delta could reconstruct `B`, but the delta must actually be smaller or cheaper than `B` to save traffic; a full-sized XOR delta is not automatically an improvement. An XOR instruction after DMA also still loads its operands from memory.

Physical-layer network coding instead exploits superposed electromagnetic signals under a suitable transmission and decoding scheme [S5]. An NVMe link does not acquire that capability by removing its filesystem.

### 2.2 Bitwise neural inference is real, but changes the model

For binary vectors encoded from `{-1,+1}` into bits, their exact binary dot product is:

$$
x^T w = 2\,\operatorname{popcount}(\operatorname{XNOR}(x,w)) - n.
$$

XNOR-Net uses binary weights and activations, with scaling, to approximate convolution [S6]. A CPU can implement the bitwise operations using its SIMD/bit-count facilities. A hardware accelerator could place the same arithmetic closer to its memory. Neither is automatically performed by an NVMe read.

Binarization requires a suitable trained or adapted model and quality validation. INT4, INT8, and native ternary models are separate choices: a ternary weight multiplied by a multi-bit activation is not simply an XNOR/popcount operation.

### 2.3 Transferable mechanisms

| Mechanism | What it removes or reduces | Commodity raw NVMe + RAM? | Principal limitation |
|---|---|---|---|
| Compute-ready low-bit weights | Weight bytes and sometimes arithmetic cost | Yes, with matching CPU kernels | Quality and packing/kernel compatibility |
| Resident weight reuse | Repeated SSD reads | Yes | Available RAM after game and kernel reservations |
| Direct DMA to final staging arena | An intermediate host copy | Yes, after correct driver work | DMA addressability, coherency, and lifetime |
| Larger contiguous reads and prefetch | Per-request overhead and exposed stalls | Yes | Bandwidth, lookahead, and memory budgets |
| XNOR/popcount inference | Multiplications in appropriate binary layers | CPU or specialized accelerator | Model must support binary arithmetic |
| GPUDirect-style storage-to-accelerator transfer | Host bounce buffer before accelerator use | Only on supported hardware/driver paths | Topology, mappings, accelerator support [S11] |
| In-DRAM bitwise computation | External movement for supported primitives | Not a stock Pi software feature | DRAM design/interface support [S12] |
| Computational SSD inference | Weight traffic across the host link | Not ordinary NVMe hardware | Programmable device, runtime, power, operator support [S13], [S14] |

**Decision:** implement compression, residency, direct DMA, and scheduled streaming first. Keep genuine near-storage computation as a separate hardware research track.

## 3. Related work and the limits of its evidence

**LLM in a flash** is the closest algorithm/layout precedent [S8]. It places parameters in flash, reuses recently activated neurons through windowing, and bundles related rows/columns into larger reads. Its demonstrations rely on sparsified networks and model-specific activation prediction. The paper discusses uncached file reads; it is not evidence of a filesystem-free kernel implementation. Its reported speedups are against particular loading baselines, not an expected raw-versus-filesystem speedup on Raspberry Pi. Its power discussion explicitly notes that lower instantaneous power produced **higher total energy** in the compared sparse generation because it took longer.

**AWQ** establishes low-bit weight-only quantization and platform-aware inference kernels as useful edge-inference techniques [S7]. Its GPU results do not prove CPU performance on XenevaOS. Use the principle—calibrate, pack, and consume in the target kernel's native format—not an assumption that the original runtime can run unchanged.

**BitNet b1.58 and bitnet.cpp** provide native ternary model and ARM-oriented kernel references [S9], [S10]. The official framework lists ARM kernels for the released conversational model. The storage cost is determined by its actual packing and non-ternary tensors, not by multiplying every parameter by the theoretical ternary alphabet entropy. Its existing model-file loader is not the proposed raw-block interface.

**NVMe offloading studies** reinforce that a framework may fail to saturate an SSD even while being I/O-bound. Ren et al. report request-size and bandwidth behavior for DeepSpeed and FlexGen, including dominant 128 KiB model reads in their block traces [S18]. These are measurements of those stacks and devices, not a universal optimum for the Pi.

**GPUDirect Storage** demonstrates a direct storage-to-GPU DMA path that avoids a host bounce buffer, while still requiring CPU control-path work [S11]. It is a precedent for buffer ownership and topology-aware transfer, not a dependency on CUDA or Linux for this design.

**Ambit** proposes in-DRAM bitwise primitives using DRAM operation and modest circuit changes [S12]. “Commodity DRAM technology” does not mean that XenevaOS can enable those primitives on arbitrary installed LPDDR.

**SmartSSD and the NVMe Computational Programs command set** establish that programmable near-storage computation is real [S13], [S14]. The cited SmartSSD combines an SSD with an FPGA and dedicated DDR; it is additional hardware. A standard command interface does not imply that an ordinary consumer SSD implements it or provides a matrix-multiply program.

## 4. Hardware feasibility and current repository boundaries

### 4.1 Raspberry Pi selection matters

The inspected repository lists Raspberry Pi **3B+** support as work in progress, not a completed Pi 5 NVMe platform. A Pi 3B+ is not a substitute for Pi 5's exposed PCIe connector. A USB-attached NVMe enclosure is a different transport, typically requiring USB mass-storage/UAS support rather than direct NVMe queues; do not report its results as native PCIe NVMe.

For a native-NVMe research board, choose **Pi 5 plus an M.2 HAT+ and a qualified SSD**, or another documented PCIe-capable ARM64 board. Raspberry Pi specifies a single-lane PCIe 2.0 connection and advertises up to 500 MB/s through the HAT [S2]. This is not a sustained inference measurement. Gen 3 operation is explicitly not certified and may be unstable [S3]; it is excluded from the baseline.

The custom kernel still needs board-specific host-bridge setup, address windows, interrupts, reset/power sequencing, and DMA behavior. Firmware recognizing an SSD as a boot source is not proof that the kernel's NVMe driver works after boot-services exit.

### 4.2 XR class versus a specific closed headset

“Vision Pro-class” describes a latency, power, and interaction target, not a promise to replace visionOS. Apple's published specifications identify visionOS, unified memory, and refresh rates; they do not establish a supported XenevaOS boot path or a raw-storage/accelerator ABI [S16], [S17]. Native boot, proprietary storage, display, GPU/NPU, and sensor access must each be established independently. A headset client that displays a remote XenevaOS session is a separate integration from running this kernel natively.

Use an accessible ARM64 development board and the existing host-viewer XR path for initial integration. Native operation on a particular commercial headset is outside the evidence established here.

### 4.3 Existing code is a starting point, not the finished pipeline

| Repository evidence | What it establishes | Required work before relying on it |
|---|---|---|
| [Project targets](../../readme.md), [ARM64 board selection](../../KernelAA64/Makefile) | ARM64 kernel; QEMU default and `rpi3` selection | A verified PCIe-capable physical-board port |
| [ARM64 PCIe](../../KernelAA64/pcie.c), especially lines 51–124 | QEMU-specific ECAM discovery/fallback | Real host bridge and DMA-window discovery; not generic Pi 5 support |
| [NVMe controller code](../../Drivers/NVMe/nvme.cpp), lines 30–34 and 246–278 | Existing x86-oriented driver and polled submission/completion | ARM64 port, explicit results, ordering, synchronization, bounded reset/error paths |
| [Namespace code](../../Drivers/NVMe/namespace.cpp), read path and lines 195–223 | Namespace/vdisk integration and a per-namespace data page | Replace intermediate page/copy behavior for model reads; reconcile LBA-versus-byte count semantics |
| [ARM64 DMA pools](../../KernelAA64/Mm/dma.c), lines 68–85 and 142–160 | Physical-page-backed small allocations, with a stated mapping caveat | Multi-page inference arenas, correct cache policy, mappings and lifetime |
| [Memory guide](MemorySystem-Guide.md) | Buddy physical allocator and TLSF heap | Reservation and pinning contract for storage/compute ownership |
| [Quest streaming guide](Quest2Streaming.md) | QEMU guest desktop displayed through host OpenXR/WiVRn | Separate native-headset and inference integration |

These are source-inspection findings, not boot or performance test results. The low-level work is safety-critical and must follow the repository's review policy. Linux or vendor implementations cited as references do not make XenevaOS a Linux-based kernel.

## 5. Performance model: the limits before implementation

### 5.1 Units and weight footprint

Use decimal `MB = 10^6 bytes`, `GB = 10^9 bytes`; binary `MiB = 2^20 bytes`, `GiB = 2^30 bytes`. Always report the actual serialized image size as well as parameter count.

For a simplified group-quantized tensor with `P` parameters, `q` payload bits per weight, group size `g`, and `s` scale/zero-point bytes per group:

$$
W_{\mathrm{packed}} \approx \left\lceil\frac{Pq}{8}\right\rceil
+ \left\lceil\frac{P}{g}\right\rceil s
+ W_{\mathrm{unquantized}} + W_{\mathrm{padding}} + W_{\mathrm{manifest}}.
$$

Actual tensor boundaries, per-row grouping, exceptions, and mixed precision can increase this result. Quantization metadata is part of the traffic; it is not free.

For illustration only, assume *all* parameters use symmetric INT4, groups of 64, one FP16 scale per group, and no other overhead. The following are **derived payload sizes [INFERENCE]**, not the sizes of named models:

| Parameters | FP16 weight bytes | INT4 + scale bytes | INT4 + scale GiB |
|---:|---:|---:|---:|
| 1,000,000,000 | 2,000,000,000 | 531,250,000 | 0.494765 |
| 3,000,000,000 | 6,000,000,000 | 1,593,750,000 | 1.484295 |
| 7,000,000,000 | 14,000,000,000 | 3,718,750,000 | 3.463356 |

Expanding the whole image back to FP16 at load time would discard much of the RAM advantage. Expand only bounded microtiles/register operands when required by the kernel.

### 5.2 Storage traffic bounds

Let `D` be the **actual nonresident bytes read for one step**, including quantization metadata, alignment/read amplification, and any rereads. Let `B_io` be sustained effective bandwidth under the chosen read size, queue depth, thermals, and contention.

$$
T_{\mathrm{step}} \geq \frac{D}{B_{\mathrm{io}}},
\qquad
R_{\mathrm{step}} \leq \frac{B_{\mathrm{io}}}{D}\quad(D>0).
$$

For single-sequence autoregressive decode, one step produces one token. For other models, a step is the defined inference unit. The rate equation is a ceiling, not a performance prediction.

For a dense decoder, essentially every dense layer's weights are needed each token; keeping a fraction resident does not make the remaining fraction disappear. A lower bound on traffic is the required weight set minus the portion retained across steps. Dynamic caches can perform worse through eviction and rereading.

The next table assumes **400,000,000 bytes/s** solely as a planning input below the Pi 5 Gen 2 link ceiling. It is **not a measured Pi bandwidth**. Values exclude compute and other overhead and are **derived [INFERENCE]**:

| Nonresident read bytes per step | Storage-only minimum time (ms) | Storage-only maximum steps/s |
|---:|---:|---:|
| 16 MiB | 41.943 | 23.842 |
| 64 MiB | 167.772 | 5.960 |
| 256 MiB | 671.089 | 1.490 |
| 1,024 MiB | 2,684.355 | 0.373 |

`D = 0` means there is no weight-storage term after warm-up, not infinite inference speed. CPU/RAM work remains. Removing the filesystem does not remove `D/B_io`.

### 5.3 Compute, RAM, and overlap

For operation count `F`, sustained compute throughput `P_eff`, and total external DRAM traffic `A` at effective shared bandwidth `B_dram`, a useful lower-bound model is:

$$
T_{\mathrm{step}} \geq
\max\left(\frac{D}{B_{\mathrm{io}}},\frac{F}{P_{\mathrm{eff}}},\frac{A}{B_{\mathrm{dram}}}\right).
$$

Count DMA writes, CPU verification reads, weight/scales reads, activations, KV traffic, and competing display/game traffic in the memory analysis. This bound does not assert perfect overlap; dependencies, startup, barriers, and contention can make the real time much larger. Quantized-kernel unpacking must be represented in the compute cost.

For `N` equal independent weight tiles, with per-tile read time `t_io`, and per-tile hash/compute service time `t_work`, ideal two-stage double buffering gives:

$$
T_{\mathrm{pipeline}} = t_{\mathrm{io}} + t_{\mathrm{work}}
+ (N-1)\max(t_{\mathrm{io}},t_{\mathrm{work}}).
$$

This is a **conditional model [INFERENCE]**: two distinct buffers, known next-tile addresses, no shared-resource slowdown, and compatible dependencies. A data-dependent expert choice or activation prediction can prevent early reads. Verification is not an uncounted third stage.

### 5.4 Cold start, batching, and quality

Cold-start time includes namespace discovery, manifest authentication, initial chunk verification, model initialization, and resident-weight loading. Report time-to-first-action or time-to-first-token separately from warm steady-state rate. A host page-cache hit is not an SSD read.

A weight tile can be reused across several ready NPC requests or prompt tokens before eviction. This amortizes reads per output but adds queuing delay, activation memory, and possibly KV memory. Use deadline-bounded batching; never optimize aggregate throughput while concealing a slow response for the player.

Sparsity only reduces `D` if the runtime can identify unnecessary tiles *before* fetching them and preserve acceptable task quality. Unstructured zero values inside an otherwise-required chunk do not save the chunk's transfer. Generic dense SiLU/GELU layers must not be assumed to have the sparsity used by [S8].

## 6. Proposed architecture and responsibility split

```mermaid
flowchart TB
    PACK[Offline quantize and pack] --> INSTALL[Privileged raw-image installer]
    INSTALL --> STORE[Dedicated raw NVMe region]
    STORE -->|NVMe DMA| RAM[Pinned RAM arenas]
    META[Authenticated manifest and execution plan] --> SCHED[Inference scheduler]
    SCHED -->|Chunk requests| DRIVER[NVMe driver]
    DRIVER -->|Queues and mappings| STORE
    RAM --> VERIFY[Verify completed chunks]
    VERIFY --> CPU[ARM64 quantized kernels]
    CPU --> RESULT[Timestamped result mailbox]
    RESULT --> GAME[Game and XR consumers]
    GAME -->|Asynchronous jobs| SCHED
```

The kernel owns the controller, namespace/region capability, DMA mappings, buffers, command lifetime, and completion status. A restricted inference service owns model admission, the compiled execution plan, quantization semantics, and compute scheduling. The game owns whether an answer is still useful for the current scene/entity state.

No game process receives unrestricted namespace reads/writes, raw physical addresses, or arbitrary NVMe command submission. The installer has a separate write capability; the inference capability is read-only. Keep the kernel's tensor knowledge minimal: it needs bounded chunk locations, not an entire machine-learning framework.

The preferred data path is **one storage DMA into the buffer that verification and compute subsequently use**. “No extra host copy” is the intended property; “no data movement” and “no CPU involvement” are not. Any hardware-required bounce or repacking must be recorded explicitly and counted, not hidden behind a zero-copy claim.

## 7. Raw model storage format

### 7.1 Region discovery and fixed banks

Provision a dedicated raw namespace, or an exclusively assigned raw region within one. The trusted boot/device configuration identifies the controller/namespace and the region's starting LBA and block count. Validate identity and bounds against Identify data; an NSID alone is not a permanent device identity. No GPT or filesystem parser is required when these bounds are supplied directly.

The baseline accepts formatted LBA data sizes of **512 or 4,096 bytes**, without separate metadata/protection-information formats. Other formats are rejected until explicitly supported. This restriction belongs to the proposed format/driver, not to NVMe generally.

Let `R` be the region's byte length and `U = 1 MiB`. Define:

$$
K = \left\lfloor\frac{R}{2U}\right\rfloor U.
$$

Banks 0 and 1 begin at region offsets `0` and `K`, each with capacity `K`. Any remainder is unused. Require an LBA-aligned region and enough bank space for its manifest and payload; use checked arithmetic. Fixed A/B banks intentionally trade capacity for recoverable updates. They require no free-space allocator or filesystem journal.

| Bank-relative byte offset | Contents | Lifetime |
|---|---|---|
| `0` through `L-1`, where `L` is the LBA size | One commit record, padded to one LBA | Written last during installation |
| `L` through `1 MiB-1` | Reserved; not payload | Zero on provisioning |
| `1 MiB` onward | Exact serialized manifest, up to 8 MiB | Immutable for the generation |
| `align_up(1 MiB + manifest_bytes, 1 MiB)` onward | Packed tensor and auxiliary-object chunks | Immutable for the generation |

A bank contains a complete model bundle, which may include a resident policy and a streamed decoder. Tokenizer tables, graph metadata, and other model assets are raw objects in the same bundle, not secretly opened as files.

### 7.2 Candidate commit record

The following defines a proposed storage contract, **not an existing XenevaOS ABI**. All integers are unsigned little-endian. Byte ranges are inclusive; the header is 256 bytes.

| Bytes | Field | Validation |
|---|---|---|
| 0–7 | Magic `XAIWGT01` | Exact eight ASCII bytes |
| 8–9, 10–11 | Major/minor version | `1`, `0`; reject unsupported versions |
| 12–15 | Header length | `256` |
| 16–23 | Generation | Nonzero; monotonically increased by installer without wrap |
| 24–27 | Bank index | Matches the bank being read |
| 28–31 | LBA data bytes | Matches Identify and the accepted formats |
| 32–39 | Bank bytes | Equals computed `K` |
| 40–47 | Manifest byte offset | Exactly `1 MiB` |
| 48–55 | Manifest byte length | Positive, at most `8 MiB`, in bounds |
| 56–87 | Manifest SHA-256 | Digest of exactly `manifest_bytes` bytes |
| 88–103 | Trusted key identifier | Selects a permitted boot-configured public key |
| 104–167 | Ed25519 signature | Authenticates the header prefix and manifest digest |
| 168–199 | Record SHA-256 | Detects corrupt/torn commit records |
| 200–255 | Reserved | All zero |
| 256 through `L-1` | Record padding | All zero |

The signature message is the ASCII byte string `XENEVA-AI-WEIGHTS` followed by one zero byte, followed by record bytes **0–103**. Use ordinary Ed25519 as specified in [S20]; do not invent cryptographic primitives. Compute the record digest over the entire `L`-byte record with bytes 168–199 temporarily zeroed, after inserting the signature. This avoids circular hashing. The record digest is a corruption check, **not** a substitute for the signature.

This signature authenticates a bundle and generation, not a physical SSD identity. The region capability independently binds the device used for deployment. It also does not prevent deliberate rollback to an older signed image; anti-rollback requires trusted persistent state beyond these two banks.

### 7.3 Manifest and chunks

Use deterministic CBOR [S19], restricted to definite-length arrays, unsigned integers, and byte strings for the storage tables. Reject tags, floating-point metadata, indefinite lengths, and trailing bytes. Signed bytes are the exact serialized bytes; do not parse and reserialize before checking the digest.

The manifest carries these required logical records:

- **Bundle:** format version, model/bundle identifier, graph ABI, required CPU features, supported context/batch limits, and total declared memory requirements.
- **Objects:** unique integer ID, role, packing/quantization ABI, dimensions and element type, stored-byte length, and ordered chunk IDs. Auxiliary objects use a byte-oriented type.
- **Chunks:** object ID, object-byte offset, bank-byte offset, padded read-byte length, valid-byte length, and SHA-256 of the *entire padded chunk*.
- **Execution description:** a graph/plan object ID and resident-object set. The graph ABI defines supported operators, shape rules, quantization/scales, and activation/scratch layouts. It must match the installed runtime; a signature does not authorize unknown operators.

Payload chunks are independently verifiable, no larger than **1 MiB**, and LBA-aligned in location and read length. The final chunk may contain zero padding; its valid length excludes that padding. Each object's valid-byte ranges must cover its stored bytes exactly once, in order, without holes or overlap. Storage extents may not overlap the commit record, manifest reservation, or one another. Chunk padding is covered by its hash. A logical chunk can require several NVMe commands when MDTS or driver limits demand it; publish the chunk only after *all* pieces complete successfully.

Use table-count and nesting limits plus checked size arithmetic before allocation. Enforce a total metadata-memory allowance, not only an 8 MiB serialized-size limit. Validate dimension products, tensor byte counts, chunk membership, graph references, and required scratch sizes before starting inference. No on-disk pointers or executable machine code are accepted.

The packer must place scales and any zero points next to the packed values consumed by a microkernel, align boundaries to its tiles, and include their ABI in the manifest. The representation is produced offline; loading should not transpose and expand a whole model on the target.

### 7.4 Update and recovery protocol

Only one authorized installer may write the region, with inference reads pinned to a generation. The target inactive bank must have no live readers; otherwise installation returns `BUSY`. Inference never observes a bank being rewritten.

1. Select the inactive bank and a generation greater than the valid installed generations. Reject generation overflow.
2. Invalidate its old commit record and make that invalidation durable before reusing its payload.
3. Write the complete packed payload and manifest to that bank. Validate lengths, hashes, signature input, and model/runtime compatibility.
4. Wait for all writes, then issue and successfully complete the required namespace Flush so payload and manifest are durable under the controller's advertised semantics.
5. Write the new commit record last. Make it durable with the appropriate FUA/Flush sequence and check completion. Read back and validate the record; installation success is reported only after durability and validation.
6. New admissions may select the new generation. Existing jobs retain their old generation until they finish; do not reuse their bank early.

At startup, validate both records and manifests and choose the highest valid generation. Equal-generation but different valid bundles are a configuration error, not an arbitrary selection. A torn record, invalid signature, or invalid manifest cannot become active. If neither bank is valid, report `NO_VALID_MODEL`; there is no fabricated fallback model.

Chunks are authenticated on each load before compute. If an active generation has a corrupt payload chunk, fail the job/model admission rather than mixing in an older generation's tensor. Selecting an older complete bundle is an explicit new admission, not an invisible mid-inference fallback.

The safety argument assumes the active bank is not overwritten and that the SSD honors its completion, Flush, and persistence contract. Do not assume that a logical-block write is power-fail atomic on every drive. The digest detects a damaged record with cryptographic assurance; two-bank recovery does not repair arbitrary device failure or dishonest persistence reporting. Fault injection and real power-cut testing remain required.

## 8. RAM hierarchy and admission control

### 8.1 Allocate by purpose, not through demand faults

Reserve separate arenas for resident weights, stream buffers, activations/scratch, KV state if applicable, and metadata/queues. Pin backing pages for DMA lifetime. Initialize and size arenas during admission; do not allocate, fault, compact, or evict unrelated game pages while a deadline-sensitive inference runs.

The admission invariant is:

$$
M_{\mathrm{OS}} + M_{\mathrm{game/XR}} + M_{\mathrm{resident}}
+ M_{\mathrm{KV}} + M_{\mathrm{scratch}} + nS
+ M_{\mathrm{metadata/queues}} + M_{\mathrm{guard}}
\leq M_{\mathrm{usable}}.
$$

`M_usable` comes from the board's actual usable memory map after firmware/reservations, not its advertised installed RAM. `S` is a stream-slot capacity and `n` its count. PRP lists, hashes, plan structures, and allocator rounding count toward the budget. Device-local/unified accelerator memory must not be counted twice.

An **illustrative 4 GiB usable-memory allocation [INFERENCE]**, not an observed XenevaOS footprint:

| Reservation | MiB | Purpose |
|---|---:|---|
| Kernel, drivers, services | 512 | Budget to verify on target |
| Game, compositor, graphics buffers | 1,024 | Scene-dependent cap |
| Resident packed weights | 1,536 | Selected fixed working set |
| KV state | 256 | Context/concurrency cap |
| Activations and compute scratch | 256 | From the compiled plan |
| Streaming arena | 64 | Up to 64 one-MiB slots; tune down when unnecessary |
| Manifest, queues, verification metadata | 16 | Enforced memory cap, not an unlimited parser heap |
| Uncommitted guard | 432 | Headroom; not secretly promised to model loading |
| **Total** | **4,096** | Admission fails if actual requirements exceed it |

This is a reservation example, not a recommendation to allocate a large ring unconditionally. Start with two slots, increase only if measurements justify their cost, and move unused allowance to headroom. A full-model-in-RAM policy is preferred when its measured complete footprint fits.

### 8.2 KV state is distinct from weights

For a conventional decoder with `L_layers` layers, batch `b`, context `t`, KV-head count `h_kv`, head dimension `d`, and `e` bytes per cached element:

$$
M_{\mathrm{KV}} = 2 L_{\mathrm{layers}} b t h_{\mathrm{kv}} d e.
$$

This is the payload for keys and values; allocator/block-table overhead is additional, and other attention architectures require their own formula. For `32` layers, batch `1`, context `2,048`, `8` KV heads, dimension `128`, and FP16 elements, the payload is **256 MiB [INFERENCE]**. More NPC sessions multiply live state even if all sessions share immutable weights.

Keep baseline KV state in RAM. Spilling growing KV state to SSD introduces a different read/write workload and is not a free extension of read-only weight streaming. On pressure, reject an admission or enforce the configured context/concurrency policy before memory exhaustion.

### 8.3 Residency policy

For a dense cyclic execution, generic LRU can evict a layer just before the next pass needs it and provide little reuse. Pin a deliberate resident subset; stream the rest through explicitly disposable slots. When every dense weight is needed once per step, prefer a policy that actually retains its chosen subset across steps rather than letting the streaming scan evict it.

For a sparse model or mixture of experts, a measured hot expert/row cache can be useful, but its hit rate and misses must be evaluated on changing game scenes, speakers, and prompts. A predictor's accuracy, false positives, and quality loss belong in the results. Zero-skipping without a trained/validated sparse execution contract is not allowed.

Never evict a buffer owned by the controller or a live compute task. CPU cache locality is a separate level: microkernels should reuse activations and packed weight tiles in registers/cache rather than repeatedly unpacking the same tile.

## 9. NVMe and ARM64 DMA contract

### 9.1 Controller and namespace bring-up

Use the NVMe specifications as the source of truth [S1], not assumptions encoded in an older driver. Required steps include:

1. Establish PCIe configuration access and MMIO windows; enable only the required command bits and bus mastering after mappings are ready.
2. Discover controller capabilities and supported memory-page sizes. Create aligned Admin queues, enable the controller, and bound readiness waits using the specified timing rules.
3. Identify controller and namespace: LBA format, namespace size, transfer limits, queue limits, and persistence behavior. Reject unsupported formats explicitly.
4. Create I/O submission/completion queues with a command-ID-to-request table. Initial bring-up may use polling; the production service must not spin indefinitely or monopolize a render core.
5. Map queues, PRP-list pages, and data pages into the device's address space and establish interrupt/completion handling.
6. Validate reads against known data, queue wrap, out-of-order completion, error status, controller reset, and both accepted LBA sizes before model execution.

### 9.2 Addressing, sizes, and request splitting

A CPU virtual address, CPU physical address, and DMA/bus address are distinct concepts. An identity mapping is valid only where the board/host bridge actually implements it. If an IOMMU/SMMU is present and enabled, its mappings and permission lifetime belong to the DMA API. If it is absent, document the trusted-device threat model: process page permissions alone cannot contain a malicious bus-mastering SSD.

Expose reads in explicit block units internally: `(namespace, start_lba, block_count, registered_buffer, buffer_offset)`. Require `block_count > 0`; convert to bytes with overflow checks. The region check must safely establish `start >= region_start` and `block_count <= region_end - start`, with `start < region_end`, before forming addresses. The NVMe Read command's NLB field is zero-based: encode `block_count - 1`, not the block count ([S1], §6.9).

Split chunks according to MDTS, NLB limits, DMA mapping constraints, and the driver's bounded request capacity. NVMe's MDTS is expressed relative to the controller's minimum supported page size; zero does not mean a zero-byte transfer limit. Respect CC.MPS and PRP boundary/list rules. Use PRPs for the baseline; use SGLs only after capability discovery and implementation. Noncontiguous data pages can be described by PRPs; do not demand a whole model's physically contiguous allocation.

### 9.3 Coherency and ordering

Hardware coherency, shared physical RAM, and a shared virtual address space are different properties [S15]. Verify the selected board's PCIe DMA path; do not infer it from CPU-to-CPU coherency or from QEMU behavior.

For noncoherent DMA, the platform API must implement direction-specific synchronization:

- Before a device reads host-written SQ/PRP data, make those writes visible to the device.
- Before handing a destination buffer to device writes, prevent dirty CPU lines from later overwriting incoming data. Use the platform's receive-buffer preparation operations.
- After device completion, make CQ/data writes visible to the CPU before it reads them, using the required synchronization and invalidation.
- Order descriptor publication before the MMIO doorbell, and completion observation before data consumption. `volatile` is not a replacement for cache maintenance or memory barriers.

Use dedicated cache-line-aligned data and queue memory so maintenance cannot corrupt neighboring allocations. Keep CPU and device ownership exclusive during noncoherent transfers. Cacheable data buffers with correct maintenance are preferable for repeated CPU consumption; mapping all weights uncached can severely harm compute. Avoid conflicting cacheability aliases. Exact barrier domains/instructions are board-specific, so the generic scheduler must call a platform DMA contract rather than hardcode a guessed ARM sequence.

### 9.4 Lifetime and failures

Retain mappings, backing pages, PRP lists, and request IDs until the controller has demonstrably stopped referencing them. A request deadline expiring does **not** prove DMA has stopped. Quarantine timed-out resources until the original command completes or a completed reset/teardown establishes quiescence; do not recycle its buffer on a local timeout.

Propagate controller status and expected/completed byte counts. Short, failed, stale-epoch, or malformed completions cannot publish a chunk. On controller failure, terminate affected jobs explicitly and perform bounded recovery outside the frame-critical path. A reset increments a software controller epoch so old completion bookkeeping cannot satisfy a new request. Do not introduce unbounded retries under an XR deadline.

## 10. Streaming scheduler and compute execution

### 10.1 Buffer ownership

Each slot carries `(model_generation, chunk_id, request_id, controller_epoch, ownership_state)`. That tuple, not merely the buffer address, identifies its contents.

```mermaid
stateDiagram-v2
    [*] --> FREE
    FREE --> IN_FLIGHT: Submit mapped reads
    IN_FLIGHT --> VERIFYING: All pieces complete successfully
    VERIFYING --> READY: Chunk digest matches
    READY --> IN_USE: Compute acquires slot
    IN_USE --> FREE: Last compute fence releases slot
    IN_FLIGHT --> QUARANTINED: Timeout or controller fault
    VERIFYING --> FAILED: Digest or layout failure
    QUARANTINED --> FAILED: DMA quiescence established
    FAILED --> FREE: Report error and release ownership
```

For coherent SMP memory, READY publication and acquisition need release/acquire ordering; this does not replace device coherency operations. For GPU/NPU consumption, release waits for the device fence, not CPU submission. A cancelled job may stop future reads, but its already-submitted reads and compute still require safe lifetime handling.

### 10.2 Bounded lookahead

Compile the next required chunk sequence offline where dependencies permit. Warm the first required chunks, then overlap loading with hash/compute. Maintain separate limits for outstanding NVMe commands, ready chunks, pinned bytes, and useful lookahead. Backpressure must stop reads before the buffer arena fills; an NVMe queue entry is not an unlimited memory reservation.

At submission and completion, check job cancellation, deadline, generation, and controller epoch. Never compute from a merely submitted or partially completed chunk. Do not make compute wait for speculative prefetch that a cancelled scene no longer needs.

Sweep request sizes such as 64 KiB, 256 KiB, and 1 MiB, and queue depths 1, 2, 4, and 8, within actual limits. These are experiment factors, not asserted optimal defaults. A one-MiB logical chunk can be split into smaller device commands without changing its digest or object layout.

### 10.3 Weight-stationary tiles and supported arithmetic

For each loaded matrix tile, reuse its packed values over the ready activation rows before freeing it. Choose row/column tiling to fit cache and scratch limits; the disk chunk boundary and microkernel tile boundary need not be identical. Preserve output accumulation dependencies and finalize an output only after all required reduction tiles complete.

Start with a verified resident INT8 policy path, then add the selected INT4 decoder family. INT4 weights often require unpacking and scaled integer or floating arithmetic; there is no universal ARM64 “INT4 matmul” instruction. Fuse dequantization into microkernels or bounded scratch rather than allocating a full expanded tensor.

Detect optional ISA features and dispatch only to compatible kernels. Do not assume DotProd, SVE, or an accessible NPU merely because a CPU is ARM64. The kernel must enable and preserve the SIMD/FP state used by inference across interrupts and task switches. A scalar reference implementation is useful for verification, but silently selecting a much slower kernel must not preserve a falsely advertised deadline guarantee.

Prefill and decode need separate plans and metrics: prompt processing can reuse weights across many activation rows, whereas single-sequence decode has much less such reuse. Batch NPC jobs only until their earliest useful completion deadline would be endangered.

### 10.4 Service interface semantics

These are proposed contracts, not exported functions already present in the tree:

| Operation | Required behavior |
|---|---|
| Admit bundle | Validate raw-region capability, active generation, graph/packing ABI, CPU features, quality profile, and total memory reservation; return an immutable generation-bound handle |
| Submit job | Accept bounded input, scene/entity version, deadline, and permitted batch/context limits; return a request ID without waiting for weight I/O |
| Fetch result | Return status, request ID, generation, scene/entity version, production timestamp, and output; never substitute an unmarked stale answer |
| Cancel job | Stop unsent work; retain submitted DMA/compute resources until safely retired |
| Release model | Drain references and fences before releasing arenas or permitting bank reuse |

Admission errors should distinguish invalid media, unsupported ABI/ISA, insufficient memory, and no valid model. Runtime errors should distinguish deadline expiry, cancellation, integrity failure, and device failure. Do not report a partially computed tensor as a successful inference.

## 11. XR/game integration, power, and quality of service

### 11.1 Rendering is not a storage client

The render/tracking thread submits no raw weight reads and waits on no model-load completion. It samples a bounded result mailbox and independently decides whether the result still applies to the current entity/scene. A predefined non-AI behavior may continue when no useful answer is available; that is a visible application policy, not a fabricated inference result.

For perspective, published display cadences imply the following **derived frame periods [INFERENCE]**. The 2024 Vision Pro specifications list the first three rates [S16]; the M5 model additionally lists 120 Hz [S17]. These periods are not the entire application compute budget.

| Refresh rate (Hz) | Display period (ms) |
|---:|---:|
| 90 | 11.111 |
| 96 | 10.417 |
| 100 | 10.000 |
| 120 | 8.333 |

Do not infer a certified motion-to-photon bound from this table or subtract sensor/driver latency as if all pipelines were serial. Establish the game's actual compositor and simulation deadlines on its target.

### 11.2 Shared resources still cause interference

Separate threads or cores do not isolate shared RAM, last-level cache, power, or the memory controller. Rate-limit inference admissions, outstanding bytes, and CPU slices; measure frame-time distributions under simultaneous gameplay and model reads. Hardware queues and NVMe priorities are not a hard-real-time guarantee against NAND/media stalls or controller maintenance.

A prototype can reserve a core for inference when SMP scheduling and interrupt affinity are verified; it must not claim that isolation before they exist. On a smaller or single-core configuration, use bounded work slices with resumable tile boundaries. Do not hold a global allocator/storage lock or disable interrupts across matmul/hash work.

### 11.3 Measure energy, not an attractive power trace

Measure total system energy per useful completed inference:

$$
E_{\mathrm{useful}} = \frac{\int P_{\mathrm{system}}(t)\,dt}{N_{\mathrm{useful\ completions}}}.
$$

Report the measurement interval, idle baseline if subtracting it, cancelled/expired work, cooling, ambient conditions, SSD temperature, CPU frequency, and throttling. Repeated reads consume power even though they do not constitute host program/erase writes. Read-only inference also does not eliminate SSD-internal media management.

Run until temperatures and rates stabilize, and report cold versus thermally steady operation. Do not generalize a short bench test to a battery-powered headset. The caution from [S8]—lower watts can still mean higher joules—is directly relevant.

## 12. Verification and experimental methodology

### 12.1 Controlled comparisons

Use the same model weights, packing, graph, kernel arithmetic, memory allowance, and device for storage-path comparisons. A filesystem baseline is a *control experiment*, not part of the final no-filesystem inference profile. It can be a temporary comparable XenevaOS adapter if available. Linux/vendor measurements can characterize hardware separately but cannot isolate a XenevaOS filesystem-bypass benefit.

| Experiment | Storage/buffering policy | Question isolated |
|---|---|---|
| A | File-based buffered reads, documented warm/cold state | Existing-path reference, including cache effects |
| B | File/direct or equivalent uncached reads into registered buffers, where supported | Filesystem path without accidental page-cache advantage |
| C | Raw reads through an explicit intermediate buffer, otherwise matched to B | Raw-path effect separated from final-buffer DMA |
| D | Raw reads directly into the final staging arena, serial | Copy/bounce removal relative to C |
| E | D plus bounded asynchronous prefetch | Overlap and queueing relative to D |
| F | E with a larger pinned resident subset, same total-memory accounting | Traffic/reuse benefit rather than raw-access benefit |
| G | Fully resident packed model, when it fits under the same application budget | Warm compute reference and cost of out-of-core execution |

If the filesystem cannot expose a matched direct/uncached control, state that limitation and restrict the causal claim. Do not credit all differences between A and E to filesystem removal. Evaluate quantization formats separately; changing precision and storage policy simultaneously obscures both causes.

### 12.2 Workloads and recorded metrics

Use deterministic recorded game inputs and a held-out task-quality set. Include stable scenes, abrupt scene changes, multiple NPC sessions, cold admissions, long conversations up to the allowed context, cancelled requests, and concurrent compositor/asset activity. State exact model identifiers/checksums, licenses, runtime revision, graph ABI, packer version, and quantization calibration procedure.

Record at minimum:

- **Storage:** submitted/completed bytes, useful bytes, amplification, IOPS, queue occupancy, request size/depth, latency percentiles, errors, and resets.
- **Memory:** peak pinned/resident/scratch/KV bytes, verified cache hits, evictions, allocation failures, and actual usable RAM.
- **Compute:** time in verification, unpack/dequantization, kernels, waiting, and scheduler/control work.
- **User-visible latency:** admission/warm-up, time-to-first-action/token, warm step latency, p50/p95/p99/max, deadline misses, and expired/cancelled work.
- **XR:** frame-time distribution and missed presentation/simulation deadlines, compared with AI disabled under the same scene.
- **Quality:** policy success/behavior metrics, perception accuracy, and decoder quality as appropriate, not just a successful output buffer.
- **Energy:** joules per useful action/token, total board/device power, thermal equilibrium, and throttling.

Use a monotonic clock and document timestamp locations. Drain queues and reset model/cache state intentionally between cold runs. Read counters at the device path so host/guest RAM cache hits cannot masquerade as SSD bandwidth. Repeat trials, retain raw samples, and report uncertainty; one average hides the tail that matters to XR.

### 12.3 Correctness and fault scenarios

| Scenario | Required observable outcome |
|---|---|
| Raw read of known content on 512-byte and 4-KiB LBA namespaces | Exact expected bytes; correct NLB encoding and region bounds |
| PRP page crossings and transfer splitting | Exact reassembled chunk; no out-of-region or unmapped DMA |
| SQ/CQ wrap, out-of-order completion, multiple outstanding jobs | Each completion retires only its original request/chunk |
| Dirty/stale CPU cache lines on the actual noncoherent path | Correct data with no neighboring-line corruption |
| Controller timeout while a buffer is referenced | Buffer remains quarantined until DMA quiescence; no early reuse |
| Cancellation or expired scene during read/compute | No late result applied to the wrong entity; all resources retire safely |
| Payload/manifest tamper, truncated records, unsupported ABI | Explicit rejection before affected compute |
| Power cut at each installation stage | Old complete generation or new complete generation; never mixed tensors |
| Memory/concurrency admission pressure | Explicit rejection or configured bounded policy; no render-time allocation storm |
| Resident versus streamed arithmetic on identical packed tensors | Matching reference outputs within a justified numerical tolerance |

QEMU with an emulated NVMe device and a raw backing image is useful for command, format, and fault tests. The host may store that image in a filesystem; the guest model path is still raw. Emulation does not prove physical DMA coherency, SSD thermal behavior, or hardware latency. Virtio-blk is a useful earlier raw-format transport but is not an NVMe validation result.

### 12.4 Acceptance criteria before a performance claim

1. **No-filesystem path:** demonstrate model discovery and inference in the AI-only profile without filesystem mounts or model-file APIs. Any pre-kernel firmware dependency is separately documented.
2. **Storage safety:** region bounds, exact bytes, request identity, reset/quiescence, and both accepted LBA formats pass the scenarios above on emulation, followed by the selected physical board.
3. **Model correctness:** streamed execution matches the resident execution of the same packed model, then meets a predeclared task-quality tolerance against the chosen higher-precision reference.
4. **Memory bound:** all peak allocations remain within admitted reservations, including concurrent NPC state, queues, hashes, and framebuffer commitments.
5. **Interactivity:** the game/XR team declares target deadlines and permitted miss rates before tuning; measured co-run behavior meets them. A slower asynchronous dialogue result cannot be relabeled as a frame-rate AI result.
6. **Causal performance:** any claimed raw-path speedup uses a matched control and measured bytes/CPU time, not a comparison with a different model or warm cache.
7. **Energy:** efficiency claims require joules per useful completion in sustained operation. Failure to improve energy is a reported result, not omitted evidence.

No universal token rate, frame budget allocation, or quality threshold can be asserted before selecting the model and game. The project should record these acceptance values in its experiment configuration rather than manufacture them in this proposal.

## 13. Development sequence and decision gates

The following is the proposed work breakdown, not a list of completed implementations.

| Gate | Deliverable | Exit evidence |
|---|---|---|
| G0 — Board and budget | Select PCIe-capable hardware, model families, game workloads, boot boundary, memory and deadline targets | Board/device facts and reproducible experiment configuration |
| G1 — Raw transport | Correct ARM64 NVMe bring-up, unit-safe region API, DMA contract, bounded completion/reset paths | Known-byte reads, boundary/queue/fault scenarios in QEMU and on hardware |
| G2 — Model image | Offline packer, signed manifest/commit records, fixed-bank installer and restricted loader | Round-trip payload identity, malformed-image rejection, interrupted-update recovery |
| G3 — Resident inference | Selected compact INT8 policy and reference arithmetic, preallocated arenas, result mailbox | Useful game action, numerical/quality checks, measured resident footprint and latency |
| G4 — Streaming inference | Selected packed decoder, explicit resident subset, buffer ring, transfer splitting, prefetch | Same-model resident/streamed equivalence and measured D-versus-latency behavior |
| G5 — Game/XR co-run | Bounded jobs, cancellation/versioning, QoS, sustained thermal operation | Live gameplay with frame/deadline, task-quality, and energy evidence |
| G6 — Hardware offload decision | Quantified remaining transfer/compute bottleneck and accessible accelerator candidate | Demonstrated benefit justifying an additional driver/hardware track |

Integrate with the existing allocator, PCIe, vdisk, service, and compositor patterns where their contracts are suitable. Do not preserve ambiguous byte/LBA aliases or silently reuse the existing x86 bounce-buffer path as “direct DMA.” Any shared API changes require caller migration and core-maintainer review, not a parallel inference-only convention that leaves contradictory units behind.

## 14. A genuine compute-near-storage research track

If the measured bottleneck remains weight traffic across the host link, the closest hardware analogue to “compute while receiving” is a **programmable storage/FPGA or near-memory accelerator**. The accelerator holds packed weights in local DDR/SRAM, receives activations and control, computes supported layer tiles, and returns smaller results. Whether this saves traffic depends on the activations, inter-layer partition, and residency; offloading one layer while repeatedly transferring large activations can lose the benefit.

A candidate must document its operator implementation, numerical format, local-memory capacity/bandwidth, host protocol, safety model, and non-Linux driver requirements. The NVMe Computational Programs specification defines program-loading/execution mechanisms [S14]; it does not supply an inference engine for every SSD. An exposed Controller Memory Buffer or Host Memory Buffer is also not proof of programmable matrix arithmetic.

The cited SmartSSD is instructive but not a baseline wearable component: its product brief lists a U.2 PCIe Gen 3 x4 device, dedicated accelerator DDR4, active power up to 25 W, and 18 W idle [S13]. Those are device specifications, not measurements of this proposal. Its form factor, power, runtime, and driver assumptions must be judged against the Pi/headset budget before attempting a port.

Ambit-style DRAM operations require compatible memory hardware [S12]. A software-only implementation on stock LPDDR cannot claim those in-DRAM operations. The practical near-term alternative is still to reduce and reuse bytes and run efficient kernels from RAM.

## 15. Risks, threats to validity, and conclusions

**Principal risks:** no verified Pi 5 port; an older x86-oriented NVMe path; incorrect DMA cache/lifetime assumptions; undercounted game/KV memory; a model whose streaming traffic exceeds its response budget; and shared-resource interference with rendering. Integrity hashing itself consumes bandwidth and CPU and must remain in the measured pipeline.

**Experimental threats:** warm host caches, unequal memory allowances, different quantization quality, mismatched filesystem controls, QEMU timing, unstable Gen 3 operation, short thermal runs, favorable static scenes, and reporting only average throughput. Each can produce an attractive number without validating the proposed product behavior.

**Conclusion:** a filesystem-free NVMe-plus-RAM model service is feasible as an architecture without inventing new storage hardware. Its performance must come from compute-ready low-bit layout, deliberately retained working sets, one-DMA staging, bounded overlap, and workload-aware scheduling. The filesystem is a software policy layer to remove from this path—not the physical reason weights are expensive to move. For real-time game/XR work, keep critical models resident and schedule larger streaming models asynchronously. True storage-side neural arithmetic remains a separate, hardware-dependent research decision.

## References

Source descriptions below delimit what each citation supports. Repository paths in section 4 describe the inspected source snapshot, not verified hardware capability.

- **[S1] NVM Express, _NVM Express Base Specification, Revision 1.4c_ (2021).** Namespaces/logical blocks, SQ/CQ, PRPs, controller capabilities, Read/Write/Flush, optional controller memory, and error handling. A concrete baseline specification, not a claim that all newer/optional features are implemented. © 2008–2021 NVM Express, Inc. ALL RIGHTS RESERVED.
- **[S2] Raspberry Pi, _M.2 HAT+ on sale now at $12_ (2024).** Official Pi 5 single-lane PCIe 2.0 topology and advertised up-to-500-MB/s transfer capability.
- **[S3] Raspberry Pi, _Raspberry Pi computer hardware: PCIe Gen 3.0_.** Official warning that Pi 5 is not certified for Gen 3 operation and connections may be unstable.
- **[S4] Katti et al., _XORs in the Air: Practical Wireless Network Coding_, SIGCOMM (2006).** Packet-level coding/side-information mechanism; not evidence about an unidentified phone deployment.
- **[S5] Zhang, Liew, and Lam, _Physical Layer Network Coding_ (arXiv:0704.2475).** Coding through coordinated electromagnetic superposition, distinct from digital packet XOR.
- **[S6] Rastegari et al., _XNOR-Net: ImageNet Classification Using Binary Convolutional Neural Networks_, ECCV (2016).** Binary convolution using bitwise operations and scaling; not arbitrary full-precision inference on I/O hardware.
- **[S7] Lin et al., _AWQ: Activation-aware Weight Quantization for LLM Compression and Acceleration_, MLSys (2024), project/publication page.** Quantization and target-aware low-bit kernels; original speedups do not transfer automatically to XenevaOS CPUs.
- **[S8] Alizadeh et al., _LLM in a flash: Efficient Large Language Model Inference with Limited Memory_, ACL (2024).** Windowing, row-column bundling, sparse-model assumptions, and power/energy limitations; see also the [full-text discussion](https://arxiv.org/html/2312.11514v3#S5.SS3).
- **[S9] Ma et al., _BitNet b1.58 2B4T Technical Report_ (2025), arXiv:2504.12285.** A native ternary model and its evaluation, not a lossless conversion of any existing dense model.
- **[S10] Microsoft, _BitNet / bitnet.cpp_, official repository.** Concrete supported ARM kernel/model combinations and existing runtime interface; a mutable implementation reference, not a bare-metal performance result.
- **[S11] NVIDIA, _GPUDirect Storage Design Guide_.** Direct storage-to-GPU DMA, CPU control path, buffer and topology requirements; not a stock Pi feature.
- **[S12] Seshadri et al., _Ambit: In-Memory Accelerator for Bulk Bitwise Operations Using Commodity DRAM Technology_, MICRO (2017).** Proposed DRAM-level bitwise mechanisms and required circuit changes.
- **[S13] AMD/Xilinx and Samsung, _SmartSSD Computational Storage Drive_, product brief.** SSD/FPGA/private-path architecture, accelerator RAM, form factor, and specified power. Vendor acceleration claims are not used as inference benchmarks here.
- **[S14] NVM Express, _Computational Programs Command Set Specification, Revision 1.2_ (2025).** A separate command set for computational programs; optional hardware support and actual programs still required. © 2008–2025 NVM Express, Inc. ALL RIGHTS RESERVED.
- **[S15] Arm / Neil Parris, _Exploring How Cache Coherency Accelerates Heterogeneous Compute_ (2016).** Distinguishes shared virtual memory, software cache maintenance, and hardware coherency. It does not establish the selected board's DMA topology.
- **[S16] Apple, _Apple Vision Pro — Tech Specs_, 2024 model.** visionOS, unified-memory specification, and supported 90/96/100-Hz refresh rates.
- **[S17] Apple, _Apple Vision Pro (M5) — Tech Specs_, 2025 model.** Separately identifies its 120-Hz capability; not used to claim kernel or accelerator access.
- **[S18] Ren et al., _An I/O Characterizing Study of Offloading LLM Models and KV Caches to NVMe SSD_, CHEOPS (2025), IBM Research publication page.** Observed offloading trace behavior for the studied frameworks and systems.
- **[S19] Bormann and Hoffman, _Concise Binary Object Representation (CBOR)_, RFC 8949 (2020).** Encoding and deterministic-encoding rules; the restricted schema and limits in this paper are proposed application policy.
- **[S20] Josefsson and Liusvaara, _Edwards-Curve Digital Signature Algorithm (EdDSA)_, RFC 8032 (2017).** Ed25519 signature definition and test vectors.

[S1]: https://nvmexpress.org/wp-content/uploads/NVM-Express-1_4c-2021.06.28-Ratified.pdf
[S2]: https://www.raspberrypi.com/news/m-2-hat-on-sale-now-for-12/
[S3]: https://www.raspberrypi.com/documentation/computers/raspberry-pi.html#pcie-gen-3-0
[S4]: https://people.csail.mit.edu/rahul/papers/cope-sigcomm2006.pdf
[S5]: https://arxiv.org/abs/0704.2475
[S6]: https://arxiv.org/abs/1603.05279
[S7]: https://hanlab.mit.edu/projects/awq
[S8]: https://aclanthology.org/2024.acl-long.678/
[S9]: https://arxiv.org/abs/2504.12285
[S10]: https://github.com/microsoft/BitNet
[S11]: https://docs.nvidia.com/gpudirect-storage/design-guide/index.html
[S12]: https://www.microsoft.com/en-us/research/publication/ambit-memory-accelerator-bulk-bitwise-operations-using-commodity-dram-technology/
[S13]: https://www.xilinx.com/content/dam/xilinx/publications/product-briefs/xilinx-smartssd-computational-storage-drive-product-brief.pdf
[S14]: https://nvmexpress.org/wp-content/uploads/NVM-Express-Computational-Programs-Command-Set-Specification-Revision-1.2-2025.08.01-Ratified.pdf
[S15]: https://developer.arm.com/community/arm-community-blogs/b/architectures-and-processors-blog/posts/exploring-how-cache-coherency-accelerates-heterogeneous-compute
[S16]: https://support.apple.com/en-us/117810
[S17]: https://support.apple.com/en-us/125436
[S18]: https://research.ibm.com/publications/an-io-characterizing-study-of-offloading-llm-models-and-kv-caches-to-nvme-ssd
[S19]: https://www.rfc-editor.org/rfc/rfc8949.html
[S20]: https://www.rfc-editor.org/rfc/rfc8032.html

## End-of-paper TL;DR — exactly how NVMe and RAM work together

**NVMe is the permanent weight store; RAM is the execution working set.** Pack the model offline into an authenticated raw image, with no model files or filesystem mounts. Load frequently reused weights into RAM once. For weights that do not fit, DMA the next packed chunk into a second RAM slot while the CPU verifies and computes from the current slot. Swap slot roles only after DMA completion, integrity verification, and the previous compute fence; do not copy a slot into another slot. Keep activations, scratch, and the baseline KV cache in separate RAM reservations. If the complete quantized model fits, retain it instead of repeatedly streaming it.

### How the weights are stored and addressed

1. **Pack for the actual compute kernel.** One concrete symmetric INT4 layout stores each group of 64 signed weights as 32 packed bytes plus one 2-byte little-endian FP16 scale. Within each byte, the earlier weight occupies the low nibble and the later weight the high nibble; decode each nibble as signed two's-complement. The packing ABI also defines matrix tiling, group boundaries, tail handling, and scale interpretation. This is an example representation, not an assertion that an existing XenevaOS kernel already consumes it. Preserve higher-precision tensors where required; never silently reinterpret them as INT4.
2. **Write immutable chunks, not loose tensors in arbitrary sectors.** Split the packed representation into independently hashed, LBA-aligned chunks no larger than 1 MiB, ordered for the compiled layer/expert access plan. Put weights and their scales together. Record each tensor's shape, packing ABI, chunk sequence, exact byte lengths, offsets, and padded-chunk hashes in the signed-manifest chain described in section 7. Graph and tokenizer assets belong in the same raw bundle.
3. **Use offsets to locate bytes without filenames.** For example, on a 4-KiB-LBA namespace, a 1-MiB chunk at bank-relative byte offset 9 MiB starts at `bank_start_lba + 2304` and occupies 256 blocks. If a single command is permitted by MDTS, its NVMe NLB field is `255`; otherwise split it while retaining one logical chunk identity. The manifest says which tensor owns these bytes and their logical order. Every addition, range, destination mapping, and length is checked before submission.
4. **Keep storage and RAM identities distinct.** An LBA is a disk location, not a CPU pointer. The driver maps pinned RAM pages for DMA; after successful completion and cache synchronization, the runtime checks the chunk hash against the authenticated manifest before releasing it to compute. A resident chunk is checked when loaded and protected from modification. Bank A/B updates retain an untouched complete generation until the replacement is durable; no job mixes generations.

```mermaid
flowchart TB
    subgraph NVME[Dedicated raw NVMe region]
        ACTIVE["Active bank: commit record + signed manifest<br/>Packed weight/scales chunks and raw model assets"]
        INACTIVE["Inactive bank: replacement bundle<br/>Never overwritten while referenced by a job"]
    end
    subgraph RAM[Reserved RAM - bounded and pinned where DMA needs it]
        MAP["Authenticated tensor-to-chunk map<br/>Chunk offset becomes a bounds-checked LBA range"]
        HOT["Resident packed weights<br/>Load and verify once; reuse across steps"]
        SLOTS["Two streaming slots<br/>A: verify and compute current chunk<br/>B: DMA next chunk; then exchange roles"]
        STATE["Activations + scratch + KV state<br/>Separate admission-controlled reservations"]
    end
    ACTIVE -->|Read and authenticate metadata| MAP
    ACTIVE -.->|Initial load into final arena| HOT
    MAP -->|Select next required chunk| SLOTS
    ACTIVE -->|Direct DMA - no host bounce copy| SLOTS
    HOT --> CPU[ARM64 quantized compute]
    SLOTS -->|Only verified READY data| CPU
    STATE <--> CPU
    CPU --> RESULT[Asynchronous timestamped result for the game]
```

### Predicted improvement — worked scenario, not a measured benchmark

**All numbers below are conditional projections [INFERENCE], not Raspberry Pi or XenevaOS measurements.** Consider one out-of-core stage that reads 64 known 1-MiB chunks per step. Assume sustained NVMe bandwidth of 400 MB/s; 100 ms of verification plus compute, evenly distributable over those chunks; 2 ms of filesystem-only overhead in the comparison path; and an extra serial host copy at 2 GB/s in the buffered baseline. Assume no repeated reads, cache hits, shared-bandwidth slowdown, or additional scheduling/interrupt cost. Both paths use identical packed weights, numerical kernels, and total RAM allowance, with no duplicate full weight cache. The baseline copy uses a reusable bounded buffer; the optimized path uses its allowance for double buffering.

Storage service takes 167.77216 ms and the optional copy takes 33.554432 ms. For the overlapped path, each chunk's read takes 2.62144 ms and its verification/compute takes 1.5625 ms. Applying section 5's two-buffer equation includes the first-read startup and last-compute drain rather than pretending both disappear.

| Configuration | Predicted stage latency (ms) | Speedup versus first row | Latency reduction versus first row |
|---|---:|---:|---:|
| File-backed, extra copy, serial execution | 303.327 | 1.000x | 0.00% |
| Raw NVMe, same extra copy, serial execution | 301.327 | 1.007x | 0.66% |
| Raw NVMe, direct-to-final-buffer DMA, serial execution | 267.772 | 1.133x | 11.72% |
| Raw NVMe, direct-to-final-buffer DMA, two-slot overlap | 169.335 | 1.791x | 44.17% |

The larger gain is **copy removal plus overlap**, not filesystem removal alone. The assumed filesystem overhead is an input to replace with measurement, not evidence that all filesystems incur it. If the baseline already transfers directly and overlaps I/O, raw access alone could yield little or no speedup. Shared-resource contention or expensive hashing could erase part of the projected gain.

This table predicts a **streaming stage**, not full-model tokens/s, NPC response time, energy savings, or XR frame rate. Add all resident-layer compute, KV/attention work, IPC, and other non-overlapped work to both sides: `end_to_end_speedup = (303.326592 ms + T_other) / (169.33466 ms + T_other)`. For an explicitly assumed `T_other = 50 ms`, the corresponding end-to-end projection is approximately **1.61x**, not the stage speedup. Real benchmark numbers require the selected model, working kernel/driver, actual SSD, and co-running game; section 12 defines how to obtain them.

**Implementation priority:** first make the raw format and DMA ownership correct; next keep useful weights resident; then measure whether copy elimination and overlap justify their complexity. No part of this design makes an ordinary SSD multiply the weights internally.
