# Mig6: Mig3 cores on a network on chip, toward an AI chip

**Status: a prototype, being explored.** This page is the working plan, not a specification:
every choice below is "for now", made to get a first system running and measured, and any of
them may change as we learn. Open questions are listed at the end; decisions that settle get
kb records, as elsewhere in the project.

Mig6 is the AI-chip line of the roadmap: built from Mig3 (not from Mig4 or Mig5), no
operating system, no MMU, physical addresses, RV32. It is not a commercial product: the only
consideration is convenience for developing numeric and AI library blocks and for AI
experiments. It gives a home to library blocks that have none yet: the network on chip
(rtl/lib/block/noc), the far atomics (AtomicUnit), the DMA. Mig6's core is Mig3's without
P (packed SIMD): the engine in each PE does the int8 work, P stays in Mig3 and returns on
an RV64 core (kb rtl/design/mig6/no_p).

## The first target

One workload defines the first milestone: the int8 fully connected layer of the int8 kernel
(sw/riscv/kernels/int8_fc, publications/2026-11-int8-kernel.md), 64 inputs and 16
outputs, run on four PEs at once, every output compared with the plain-C reference, the
cycles compared with one Mig3: 9 220 cycles in plain C (Mig6 has no P; Mig3's P version
takes 2 560). Reached 2026-11-19 (test design_mig6_fc_layer): one PE 9 270 to 9 370
cycles, four PEs 2 525 to 2 545, 3.7 times faster, every output as the reference's.

## The system, for now

```
                                +-----------+
                                |  shared   |  network interface,
                                |  memory   |  AtomicUnit, RAM
                                +-----------+
                                      |      edge link: node (1,2)
              +-----------+     +-----------+
              |  PE (0,1) |-----|  PE (1,1) |
              |  hart 2   |     |  hart 3   |
              +-----------+     +-----------+
                    |                 |
              +-----------+     +-----------+
              |  PE (0,0) |-----|  PE (1,0) |
              |  hart 0   |     |  hart 1   |
              +-----------+     +-----------+

  y grows north, as in NocMesh; every line is the NoC, two networks (Mig6Noc: a NocMesh
  each, routers and links): requests and answers; outside the PEs
```

- **A 2 x 2 mesh of PEs** (NocMesh, one slice): enough for a real parallel speedup and real
  network traffic (up to two hops with XY routing), small enough to simulate on a laptop.
  The mesh is parameterized; a larger grid is a parameter.
- **Shared memory on an edge link** of the mesh, outside the grid, so all four nodes are PEs:
  a network interface, AtomicUnit (atomics done next to the memory) and a RAM. It is node
  (1, 2), on the north link of PE (1, 1): XY routes go along X first, so every request
  reaches it through (1, 1). On the east link of (1, 1), as node (2, 1), the requests of
  (0, 0) and (1, 0) would leave the mesh at (1, 0)'s east edge instead.
- **Not fair, for now:** router (1, 1) takes its inputs in turn (round robin), and its
  south input carries PE 0's and PE 1's requests together, so PEs 2 and 3 get a third of the
  memory each, PEs 0 and 1 a sixth (in design_mig6_noc they finish about 35% later). The
  usual cures: arbitration by age or by source, or more memory ports.

## What travels on the NoC, for now

Only memory requests and their answers: one protocol, the loads, stores and atomics that
cores, DMA engines and future engines all speak. No custom messages between PEs: they look
simple at first and scale badly (more packet kinds, special cases in every network
interface, new ways to deadlock, a programming model that does not carry over).

- **Requests,** from a PE to the shared memory: read, write, atomic, LR and SC, with the
  address, the operation, and the data and strobes of a write.
- **Answers,** from the shared memory back to the PE: the data of a read or an LR, the old
  value of an atomic, the status of an SC.
- **PEs talk only to the shared memory,** for now. Reading or writing another PE's local
  memory would be the same protocol with another destination (an address window), not a new
  kind of packet; it may come when chained layers pass data from PE to PE.
- **Two networks, one per message class:** requests on one, answers on the other, each a
  NocMesh. If requests fill their network, answers still get through and free room, so the
  two never block each other (no protocol deadlock), by construction. Commercial chips do
  the same (AMBA CHI's channels, Intel's rings, Tilera, OpenPiton): on a chip wires are
  cheap, buffers and allocators are not, and each network gets its own width. Virtual
  channel classes in one network would need a router change; they may come later.
- **One virtual channel per network, for now,** so a PE's requests to the shared memory
  keep their order: they take the same XY path on the same channel, and AtomicUnit serves
  them as they arrive. A PE's result stores are in memory before its barrier `amoadd`,
  without acknowledgements of writes.

### The messages, for now

Mig6NocPkg (`mig6_noc_pkg.sv`) owns them, not the library and not Mig6Pkg: it moves to the
library once the format settles, after the layer runs. A message's head is the library's
(the route, `dest_x` and `dest_y`, which the routers read), then the package's fields.

```
  requests, 52-bit flits:
    head    | dest 4 | op 3 | src 4 | size 3 | len 4 | addr 32 | cmo 2 |
    WRITE   | zero 16 | data 32 | strb 4 |       (body; an SC's the same)
    ATOMIC  | zero 14 | operand 32 | atop 6 |   (body)

  answers, 39-bit flits:
    DATA    | dest 4 | op 3 | data 32 |         (a burst's first word)
    body    | zero 7 | data 32 |                (a burst's next words, one a flit)
    ACK     | dest 4 | op 3 | status 32 |       (an SC's)
```

- **A word at a time, or a burst of words:** a request reads or writes up to a word (32
  bits, 4 strobes); a READ with `len` above 0 reads `len + 1` words, 4 bytes apart (the
  request channel's `req_len`, AXI's ARLEN; every other request has `len` 0). The field is
  in every request (user's choice 2026-11-23, the most generic: an opcode for bursts would
  spend the free opcodes; kb rtl/design/mig6/bursts).
- **Packets of one or more flits:** READ, LR and CBO are a head alone, WRITE, SC and ATOMIC
  a head and a body. An answer is one packet: the word of a READ or an LR, the old word of
  an ATOMIC (DATA), an SC's status (ACK: RISC-V's SC result, 0 success, 1 failure, what the
  core writes to rd; as AXI answers a write on B, OKAY or EXOKAY); a burst's DATA is its
  head with the first word and a body flit for each next. One packet, not a packet a word:
  when this was decided a router passed a head flit every 3 clocks and body flits one a
  clock (now 1 clock a head: kb rtl/design/mig6/noc_alloc), and a head costs its fields.
- **LR and SC are opcodes,** the exclusive READ and WRITE (the request channel's
  `req_excl`).
- **No IDs:** an answer goes to the request's `src`. A PE's requests and answers stay in
  order, so a PE matches answers to requests by counting. This holds while a PE talks to one
  destination (see Open questions).
- **An opcode list per network,** 3 bits each: requests READ, WRITE, ATOMIC, CBO, LR, SC;
  answers DATA and ACK (an SC's; later acknowledged writes). The free codes are room for
  lines and error answers.

### The network interfaces, for now

Two, in rtl/design/mig6 with Mig6NocPkg: Mig6PeNetIf in a PE, Mig6MemNetIf at the shared memory.
Each faces the library's request channel, a word wide (valid/ready, read answers in order
with no ready), so anything that speaks it attaches: a core, a DMA through a `ReqMux`,
AtomicUnit and a RAM.

- **Mig6PeNetIf** turns a request into a head and a body flit, sent while the router has
  credits, and takes the request with its last flit. Answers go straight to the requester,
  every flit an answer (a burst's `len + 1`), credits straight back: it holds no answer and
  limits nothing. The core's line-wide port reaches it through the library's
  ReqDataWidthDown (a line read a burst of its words answered as a line, a line write its
  strobed word, a word or less the word its address names; kb
  rtl/lib/block/req_data_width_down/design).
- **Mig6MemNetIf** buffers request flits (the credits it gives), passes a request on with
  its body to a ReqBurstSplit (a burst READ as its words, one a clock) and from there to
  AtomicUnit and the RAM, and drops CBOs (nothing caches the shared memory). Answers have no
  ready, so a word that is answered goes to the memory only when its answer has a place: at
  most D owed (the words in the memory, a FIFO of answer flits waiting for a credit), so a
  burst of any length passes a word at a time. A burst's answer packet leaves as its words
  come (cut-through): the answer network has this one source, so a pause inside a packet
  blocks nobody; with more sources, packets of a bounded size, each sent once its words are
  in (kb rtl/design/mig6/bursts).
- **The exclusive monitor** is in Mig6MemNetIf, where every request to the shared memory
  passes with its source: a reservation per PE (a word). An LR reserves; any write, atomic
  or successful SC of the word ends every reservation of it; an SC is decided when no
  answer is in the memory, so its ACK, made there, goes behind the answers before it (kb
  rtl/design/mig6/far_lr_sc).
- **Backpressure is the credits:** while D answers are owed, Mig6MemNetIf takes no
  request, returns no credit, and the wait spreads back router by router until a PE's Mig6PeNetIf
  holds `req_ready` low. Answers drain on their own network, so it ends.

## A PE: Mig6Pe

```
  Mig6Pe:
    Mig3 core: data, local --------------------+--> local memory (a scratchpad)
               I-cache misses --> address -----+    (fixed priority: the core's data first,
               D-cache, far   --> decode       |     the I-cache's misses, the DMA)
                                    |  +-------+
                                    |  |    +--> network interface --> router
                                    |  |    |    (round-robin: the core, the DMA)
                                    +--|----+
                                    +--|--> DMA's registers
               DMA ---> address -------+
                        decode  ------------+
```

- **One core a PE, for now.** A PE may later get a matrix engine or a second core without
  changing the grid.
- **Local memory, a scratchpad:** code and private data, private to the PE. The core's loads
  and stores to it skip the D-cache: they go on a data port of their own, answered in the
  clock after the request as a cache hit is, and no cache holds a copy, so the PE's DMA (and
  later its engine) can write it with nothing going stale. Code still comes through the
  I-cache, whose misses share the memory's port; the core's data wins it (ReqMux by fixed
  priority, so the core's ready never depends on the address). The D-cache stays, for what
  is far: regions behind the network that may be cached (none yet: the cached alias below,
  when a measured case needs it). Arm's Cortex-M7 and Cortex-R5 pair TCMs and caches the
  same way (kb rtl/design/mig6/scratchpad).
- **A DMA:** the library's DmaSifiveSplit (SiFive's PDMA map, sw/riscv/drivers/dma.h), its
  registers the region dma; its done and error are sources of the PE's PLIC (the library's
  Plic, sw/riscv/drivers/plic.h, the region plic), whose one context is the core's machine
  external interrupt (kb rtl/design/mig6/plic). Its read channel, its write channel and the
  core's memory port reach the local memory and the network interface through a small
  crossbar of ReqDemux and ReqMux, so the core works on local memory while the DMA waits
  for the network, and the DMA's writes never wait behind the answers its reads are owed
  (kb rtl/design/mig6/dma, dma_depth). A word a transaction, or a burst of up to 8 words
  where source and destination are at word starts (cfg dma_max_burst; kb
  rtl/design/mig6/bursts), up to 8 in flight (cfg dma_depth).
- **Network interface:** the PE's door to the NoC; requests to the shared memory leave
  through it as packets, answers come back.
- **The same program on every PE** (SPMD): each finds its part from `mhartid`, the RISC-V
  hart ID, a parameter of the PE (Mig3 reads 0 today).
- **Address decode by the memory map:** the region's target (`pma_of`, see The memory map)
  sends an access to the local memory or to the network interface.

The modules around it:

```
  Mig6 (the top, for simulation):
    Mig6PeGrid: PE p = Mig6Pe g_pe[p].u_pe, node (p % MESH_X, p / MESH_X)
                Mig6Noc: the two meshes
         || the edge link
    the shared memory: Mig6MemNetIf --> AtomicUnit --> SimLatencyRAM
```

Mig6PeGrid computes each PE's hart ID and node, so a PE and its node always agree; what sits
at the grid's edge (one shared memory now) is the top's.

## Memory: why no coherence and no L2 yet

Coherence is a problem of copies: it arises only when two places hold the same data and one
writes it. Mig6 keeps one copy of everything, for now:

- **Local memory is private, and no cache holds it:** a scratchpad on the core's data
  port (code is copied into the I-cache, read only, as code always is).
- **Shared memory is not cached** through its region `shared`: every load and store to it
  goes through the NoC to the memory (Mig3's uncached requests); the only copy is there.
  Data a program chooses to cache goes through a second window, `shared_cached` (Ways to
  cache shared data, below).
- **Synchronization by atomics at the memory:** a barrier is an `amoadd` on a counter in
  shared memory, done by AtomicUnit next to the RAM, the only place the counter lives.

The price: a shared access is a round trip over the network, so programs touch shared memory
deliberately and rarely. An L2 would cache a large slow memory; here the shared memory is a
simulated RAM and the local memories are the fast level, so there is nothing for it to do.

### Ways to cache shared data, case by case

Data that many reads use and few writes change (written in one phase, read over and over in
the next) is worth a fast copy. Two ways, both meant to be used, each where it fits:

- **Copy it into local memory:** read the shared data once (the PE's DMA, or a copy loop)
  into the local memory, the PE's private scratchpad; no coherence question at all. PULP's
  and Snitch's way (a DMA into a local scratchpad).
- **A cached alias of the shared memory:** the same memory as a second region of the map,
  `cacheable: yes` (as MIPS's kseg0 beside kseg1). Mig6's D-cache writes through and does
  not allocate on stores, so no dirty line can overwrite another PE's words; only stale
  reads remain, and software removes them: `cbo.inval` of the range after the barrier that
  ends the writing phase (the bulk-synchronous way, as GPUs' non-coherent L1 caches). Flags
  and counters only by AMOs (they never hit) or through the uncached region: a load that
  spins on a cached copy would spin forever. One alias per address within a phase: a store
  through the uncached region does not update a copy cached through the other.

The alias is the region `shared_cached` (step A1, 2026-11-26): the same 1 MiB at
`0x90000000`, `alias_of: shared`. A PE's caches see its own address (the D-cache keeps its
lines); beyond the PE's network interface the access has shared's address (Mig6PmaPkg's
`phys_of`: the top bits replaced, the offset kept), so the network and the shared memory
see one address per byte: an LR through one window and a store through the other meet at
the exclusive monitor, and AMOs and LR/SC are allowed through either (the cache sends them
to the memory and drops its copy of the line). A line fill is one read burst
(ReqDataWidthDown in front of the network interface). The rules for programs are
sw/riscv/drivers/cbo.h's (cbo_inval_range, MIG6_CBO_BLOCK_SIZE); test/design/mig6
cached_alias runs them on four PEs. Should shared data ever stay cached without such rules,
coherence comes back as a choice: a directory protocol (MSI/MESI).

Which way, when. What decides is reuse, against the two sizes: a PE's D-cache holds 1 KiB, its
local memory 64 KiB. The D-cache serves one miss at a time and the core waits on each (about
10 cycles a line of 8 bytes); the DMA keeps up to 8 bursts in flight and can overlap compute
(double buffering, not done yet). Measured on the int8 layer (kb
test/design/mig6/fc_layer_cached): the weights by DMA 3.12 times one PE, through the alias
2.82.

- **Bulk data a phase reads whole: the DMA into local memory.** A fully connected layer's
  weights at batch 1 are used once each per input: streaming, where a cache only adds misses
  and invalidations. Weights reused across inputs also go by DMA: copied once into 64 KiB
  they stay, where 1 KiB of cache would evict them. Data larger than the D-cache and reused
  is tiled into local memory by the DMA, never read through the alias (it thrashes).
- **Data read by computed addresses: the cached alias.** A DMA must know its addresses
  before it starts; the cache fetches only the lines a program touches: an embedding's row
  chosen by a token, a lookup table (exp or activation tables, quantization tables), sparse
  indices, hash tables, trees, graphs.
- **Small data every PE reads again and again: the cached alias.** The layer's input vector
  (each PE reads all of it, again for every one of its rows), biases, scales, parameters; a
  convolution's small filters, reused at every pixel, fit too.
- **A read where a copy is a burden: the cached alias.** Code that takes pointers (a library,
  generic C++), a few words read once: one miss instead of many uncached round trips, no DMA
  to set up.
- **Never through the alias:** writes (the D-cache writes through and does not allocate: the
  alias makes no store faster), flags, counters and barriers (through shared or by AMOs).

A matrix engine (the AME plan) splits the same way: its operand tiles stream by DMA or by the
engine's own loads, the scalar side's tables and parameters come through the cache.

## The memory map, for now

`cfg/mig6_pma.yaml`, PMA-style (physical memory attributes, as the RISC-V privileged spec
names them): every region with the properties hardware asks, each by name, so that no part
decides by "is it I/O?". `tools/pma_gen.py` checks the map (no overlaps, sizes powers of 2,
bases multiples of their sizes, an io region not cacheable, an alias onto a region of its
size and target) and generates Mig6PmaPkg (`pma_of(addr)` for the caches, Mig6Pe and its
assertions; `phys_of(addr)` for the network interface's address), `sw/riscv/mig6/mig6_pma.h`
and `mig6_pma.hpp` for programs, and the linker script `mig6.ld`.

- **local** at `0x00000000`, 64 KiB: a PE's local memory, code and data, the same addresses
  in every PE (one binary for all); not cacheable: a scratchpad on the core's data port;
  reservable (LR/SC decided by the exclusive monitor at its port, which sees the core's
  and the DMA's writes: kb rtl/design/mig6/local_lr_sc); no AMOs (no AtomicUnit in front of
  it).
- **plic** at `0x0C000000`, 4 MiB (the spec's map up to context 0's claim register): the
  PE's PLIC; io, never cached; target devices.
- **dma** at `0x0C420000` (Mig3's offset), 4 KiB a channel, one channel: the PE's DMA's
  registers; io, never cached; target devices (the core's memory port to the DMA's register
  port; AddrDecode tells the two devices apart).
- **shared** at `0x80000000` (where RISC-V platforms put main memory), 1 MiB: the shared
  memory at the mesh's edge, through the PE's network interface; never cached (one copy);
  AMOs (the AtomicUnit in front of it); reservable, LR/SC done at the memory by its
  exclusive monitor (a reservable region behind the network: the core sends them far).
- **shared_cached** at `0x90000000`, 1 MiB: the shared memory again (`alias_of: shared`),
  cacheable: the D-cache keeps its lines; the PE's network interface sends shared's
  address, so AMOs and LR/SC work as through shared. For data written in one phase and
  read in the next, `cbo.inval` of the range after the barrier (Ways to cache shared data).
- **Other PEs' local memories** over the NoC: not needed by the first target; later, as more
  regions with target net.

An access outside every region stops the run (Mig6Pe: `a_in_region`; later an access
fault).

## The layer on four PEs

- **Split by outputs:** each PE computes 4 of the 16 outputs, from its 4 rows of the weights
  and the whole input, with the plain-C kernel (Mig6 has no P).
- **Data, for now:** one binary in every PE's local memory; every hart makes the same data
  there (the generator of Mig3's test, the whole layer, though it needs only its rows)
  before the first barrier, so the layer reads only local memory. Fetching the data over
  the NoC (loads or DMA) is a later step, and a comparison: data local against data
  fetched.
- **Results:** each PE stores its 4 outputs to shared memory (one word), then arrives at the
  barrier; hart 0 waits for all four, checks the outputs against its own whole-layer run
  and prints the cycles: one PE's (that run) against four PEs' (first barrier to second, its
  view: the slowest PE, the stores and the barrier); then every hart exits (see Ending a
  run). Each PE's rows take 2 425 to 2 500 cycles, the stores and the barrier about 90
  (kb test/design/mig6/fc_layer).

## Ending a run, for now

Every hart ends its program with a semihosting exit; each PE's debugger in the testbench
(test/design/mig6/tb) serves its semihosting calls, prints included.

- **A status other than 0** fails the run at once, whichever hart it was.
- **Status 0:** the hart's ID comes with the exit, in a2 (Mig6's exit puts `mhartid` there,
  test/design/mig6/mig6_exit.c: the debug port reads registers, not CSRs). The testbench knows
  how many harts there are; the ID must be one of them, must not have exited before, and must
  be the HART_ID of the PE that exited. When every hart has exited, the run passes.
- **`+max_cycles`** without that end fails the run, naming the harts that have not exited.
- **Timeouts inside a program**, so that it can say what it waited for: `semihost::Timeout`
  (sw/riscv/semihosting/semihost_timeout.hpp) on the semihosting clock, SYS_CLOCK. The
  testbench answers with simulated time, a centisecond of `+clocks_per_cs` clocks (default
  100), so a timeout in milliseconds is a few thousand clocks here and real time on QEMU.
  Each reading halts the core for the debugger; a loop whose cycles are measured takes its
  deadline from the `cycle` CSR instead (the barrier).
- **Printing:** a line buffer per PE, so that the lines of PEs running at once never mix,
  however a program prints (a character a call, a string a call). Every line gets the hart's
  prefix, one PE or many:

  ```
  [hart 2] hartid: 2
  [hart 0] hartid: 0
  ```

  What is left in a buffer is printed at the hart's exit, and before a failure's message.

## The chunks, for now

1. This page.
2. Mig6Core: a copy of Mig3's core (rtl/design/mig3 without Mig3Cpu and its devices),
   renamed and nothing else; Mig3 stays as it is (done 2026-11-15: sv2v of Mig6Core and
   Mig3Core identical but for the names). The `@kb:` tags still point to Mig3's records.
3. Mig6Pe without the network: core and local memory, a `HART_ID` parameter that `mhartid`
   reads; a testbench for N cores; a program that prints its hart ID, on one PE (done
   2026-11-15: test design_mig6_mhartid).
4. The same program on four PEs (2 x 2), every hart ID exiting once (done 2026-11-15:
   TbMig6 with four PEs, line buffers with the hart's prefix).
5. The network interfaces, in rtl/design/mig6 for now: the one-VC mesh tested in the
   library (done 2026-11-16: NocMesh's test, 2 x 2 with one VC; it fixed NocSwitchAlloc
   struct for one VC); Mig6NocPkg, the messages (done 2026-11-16); a PE's network interface
   and the shared memory's, joined without a mesh, with a stand-in core in the testbench
   (done 2026-11-16: test design_mig6_net_if); then the 2 x 2 meshes with four stand-ins
   (done 2026-11-17: Mig6Noc, test design_mig6_noc, a shared counter's adds atomic).
6. Mig6Pe with the network interface; Mig6: four PEs, Mig6Noc, the shared memory at the
   edge (done 2026-11-18: Mig6PeGrid and Mig6, TbMig6 runs Mig6, every program's output
   unchanged); a program where every hart writes its ID to shared memory and arrives at a
   barrier (done 2026-11-18: test design_mig6_barrier, every hart sees every ID after it;
   the barrier takes 50 to 88 cycles, the PE next to the memory first; programs' -march
   rv32ima).
7. The layer on four PEs, outputs checked, cycles against one Mig3 (done 2026-11-19: the
   kernel moved to sw/riscv/kernels/int8_fc with a rows version; P out of Mig6, kb
   rtl/design/mig6/no_p; test design_mig6_fc_layer, 3.7 times one PE; the data made by each
   hart in its local memory, not preloaded by the testbench).
8. A DMA in each PE, so that the weights can start in shared memory and each PE fetches
   its part; cycles against the run with local data. In steps:
   a. The local memory as a scratchpad on the core's data port, the D-cache for far regions
      only (done 2026-11-19: ReqMux by fixed priority, kb rtl/lib/block/req_mux/fixed_priority
      and rtl/design/mig6/scratchpad; fc_layer's one PE 9 234 cycles instead of 9 314, its
      misses gone).
   b. The DMA (the library's DmaSifive, its registers the region dma, polled): the PE's
      requesters and targets as a 2 x 2 crossbar of ReqDemux and ReqMux (core and DMA, local
      memory and network interface), so the core works on local memory while the DMA reads
      the network (done 2026-11-20: kb rtl/design/mig6/dma; test design_mig6_dma_check, 320
      bytes shared to local: 1 122 cycles for the PE one router from the memory, about 1 775
      for two, 2 384 to 2 536 for three; local to local 424; so a round trip, a word at a
      time, sets the speed, about 8 cycles a router, not the four PEs' contention). The PLIC
      in each PE, the DMA's done as an interrupt (done 2026-11-20: kb rtl/design/mig6/plic;
      test design_mig6_irq_check, 64 bytes local to local: done seen polled 108 cycles after
      run, the handler entered at 111, main back at 182: the interrupt comes as fast as
      polling sees done, the handler's claim, clear and complete cost about 70). The layer
      with its data fetched by DMA (done 2026-11-20: kb test/design/mig6/fc_layer_dma; four
      PEs 5 212 cycles against 2 541 with the data local, 1.77 times one PE instead of 3.63;
      a PE's fetch of 336 bytes 1 312 to 2 667 cycles by its distance, its compute 2 450:
      the slowest fetch adds to the layer). Local LR/SC by an exclusive monitor at the
      local memory's port, where the core's and the DMA's writes meet: every LR/SC is an
      exclusive request now (done 2026-11-20: kb rtl/design/mig6/local_lr_sc; test
      design_mig6_lrsc_local, an SC fails after the DMA's write, the hart's own store or an
      interrupt handler's store to the reserved line, succeeds alone or after a DMA write
      elsewhere); then the core's own reservation (Mig6Atomic) went, unused (done
      2026-11-20: an SC's status comes back as loaded data, every program's cycles
      unchanged). Then the DMA's improvements, measure, discuss, improve, against the fixed
      benchmark fc_layer_dma (traced first: a far PE's word 31 cycles, 84 % of it the
      network's round trip, about 4.2 cycles a router each way; the DMA had one word in
      flight): the library's DmaMover with read and write channels and DEPTH transactions in
      flight, DmaChannel with an issue pointer (kb rtl/lib/block/dma/pipelined_mover,
      issue_pointer); Mig6Pe with DmaSifiveSplit at depth 8, its reads and writes on their
      own demuxes (done 2026-11-20: kb rtl/design/mig6/dma_depth; dma_check 320 bytes on the
      far PE alone 2 296 to 408 cycles; fc_layer_dma four PEs 5 059 to 3 651 cycles, 1.82
      to 2.52 times one PE). Traced again: a router passes a packet every 3 clocks (one VC,
      a head's 3-clock pipeline), so four PEs got about 0.3 words a clock at a memory that
      takes one. Bursts, alone (the user's plan: bursts, then faster routers, then both):
      the library's channel with req_len, the DMA's read bursts, ReqBurstSplit, Mig6's
      network with a len in every request and an answer packet a burst (done 2026-11-23:
      kb rtl/lib/block/bursts, dma/read_bursts, req_burst_split/design,
      rtl/design/mig6/bursts; dma_max_burst 8: dma_check far PE alone 408 to 200 cycles,
      all four at once 976 to 504; fc_layer_dma 3 651 to 3 163 cycles, 2.91 times one PE).
      Then measured: Mig6MemNetIf's D 4, 8, 16 changes nothing (its gate waits on the
      answer network's credits); the routers' buffers of 4 flits a VC are shorter than a
      credit's round trip (5 clocks and more), so a link carried at most about 0.8 flits a
      clock: 8 flits a VC (cfg noc_buf_depth; done 2026-11-23: kb
      rtl/design/mig6/noc_buffers; dma_check all four 504 to 408 cycles, far PE alone 200
      to 160; fc_layer_dma 3 163 to 3 075 cycles, 3.00 times one PE). Then faster routers:
      the library's allocators serve requests (kb rtl/lib/block/noc/allocation), a head may
      ask VC allocation in the clock it reaches the front (kb rtl/lib/block/noc/route_early:
      2 clocks a router instead of 3, the same longest path); Mig6 uses it (cfg noc_route;
      done 2026-11-24: kb rtl/design/mig6/noc_route; a far 4-byte copy 58 to 50 cycles,
      fc_layer_dma 3 075 to 3 016 cycles, 3.06 times one PE). Then combined allocation
      instead of the textbook's speculative one (a head given its output VC as it wins the
      switch, valid for XY routing with any free VC of a port: kb
      rtl/lib/block/noc/combined_alloc; 1 clock a router, the router's longest path 3.76 to
      5.18 ns at one VC, under Mig6Core's 5.5): Mig6 uses it (cfg noc_alloc; done
      2026-11-25: kb rtl/design/mig6/noc_alloc; a far 4-byte copy 50 to 42 cycles, all four
      PEs 376 to 344, fc_layer_dma 3 016 to 2 956 cycles, 3.12 times one PE). The router
      track ends here; lookahead routing is the lever if a network needs more VCs.
   c. The cached alias of the shared memory (a region, the D-cache's first use): the weights
      by loads through the D-cache, a third way to compare (done 2026-11-26: the region
      shared_cached, line fills as bursts, kb rtl/design/mig6/cached_alias; fc_layer_cached
      2.82 times one PE against the DMA's 3.12: the D-cache serves one miss at a time, about
      as many cycles as the DMA's whole fetch; kb test/design/mig6/fc_layer_cached). The DMA
      stays the way for bulk data, the alias where a copy is a burden.
9. Then the engine in a PE (a small int8 matrix unit, the systolic sketch in rtl/lib/ai),
   number formats (OCP MX, FP8), softmax and normalization.

## Open questions

- **Ordering of a PE's stores and its barrier:** settled for now by one request network
  with one virtual channel (see What travels on the NoC). If requests are ever spread over
  several virtual channels for speed, or a PE writes to more than one destination, they need
  ordering again: the memory side answers writes (ACK) and `fence` waits for them; answers
  from several destinations may also need IDs.
- **Other PEs' local memories** as address windows over the NoC (the same protocol): when
  chained layers need to pass data from PE to PE.
- **LR/SC on the shared memory:** a reservation lives in a core, so another PE's store to
  the reserved word does not end it, and an SC would succeed when it must fail. Decided
  (2026-11-18), in two steps. First: the shared region is not reservable, and an LR or SC
  outside a reservable region stops the run (Mig6Core: `a_lr_sc_reservable`; later an
  access fault). Then LR/SC done at the shared memory: the library's channels carry
  `req_excl` and `req_rsp` (kb rtl/lib/block/answered_writes, rtl/lib/block/cache/exclusive),
  the network LR and SC with Mig6MemNetIf's monitor (the library's ExclusiveMonitor),
  and the core sends LR/SC far to a region reservable but not cached; the shared region is
  reservable (done 2026-11-19: kb rtl/design/mig6/far_lr_sc; test design_mig6_cas_check,
  four harts count to the same total with compare-and-swap as with amoadd). AMOs already
  cover barriers, counters, flags and locks; LR/SC adds compare-and-swap. In a PE's local
  memory, which its DMA writes too, LR/SC are decided the same way, by a monitor at the
  local memory's port (done 2026-11-20: kb rtl/design/mig6/local_lr_sc).

## References

Systems closest to this shape (cores with local memories and DMA, connected by a network,
no cache coherence): the PULP cluster and Snitch, and Occamy (many Snitch clusters on a
network), from ETH Zurich and Bologna's PULP platform. For the engine and attention later:
PULP's ITA (integer softmax for quantized attention), RedMulE (a matrix engine beside a
RISC-V cluster), Berkeley's Gemmini.
