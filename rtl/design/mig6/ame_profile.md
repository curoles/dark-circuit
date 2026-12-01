# Mig6 and AME (the Attached Matrix Extension): the profile

What of RISC-V's draft Attached Matrix Extension Mig6 implements, from which text, with which
engine and protocol, and how it is measured. Decisions here come before any RTL (the user and
the agent agreed them one at a time, 2026-11-26 to 2026-11-30); the knowledge base records them
(`kb/rtl/design/mig6/ame_profile.yaml`; the chunks' records beside it).

## Version

The draft is not ratified and still changes (no version number). We follow one snapshot:
github.com/riscv/riscv-attached-matrix-extension, branch main, commit
8d27acdcee7a189aad4e2907412e0c40a9d4b9e2 (2026-08-16), "our AME". A later draft is a deliberate,
dated update of this profile, not a drift. The spec's text is in that repository's `src/`
(intro, state, programming_model, instructions, datatypes, parameters, backend_management).

## Why AME

- **No vector extension needed:** AME is "isolated", it does not require RVV; Mig has no V.
  The other RISC-V matrix efforts (the Integrated Matrix Extension, the Vector Matrix
  Extension) build on V.
- **A concrete ISA forces the engine's decisions** (types, tiles, loads and stores,
  accumulators, errors) instead of inventing them.
- **Its model fits a small engine:** square tiles in matrix registers, accumulators as the
  destination of every multiply, the datatype kept per register (Md, Ad), a backend a hart
  owns (ame.acquire, ame.release).

## The profile

- **Parameters:** tile side N = 4 (AME_NELEM 16), AME_UNIT_DATATYPE_SIZE 8 (an int8 tile fills
  one M register, 128 bits), AME_NUM_M_REGS 16 (the draft's minimum), AME_NUM_ACC_REGS 1 (a
  4x4 int32 accumulator, 512 bits). Why N = 4: each PE computes 4 rows of the layer, so one
  tile row; the engine is estimated at about a router's area (to be measured), where N = 8
  would exceed Mig6Core's logic and leave half of each tile idle.
- **Types:** int8 operands, int32 accumulation. Others (FP8, OCP MX, bf16) in later profiles.
- **Instructions:** ame.acquire, ame.release; msettyp, asettyp (the datatypes), mgettyp,
  agettyp; mls.rm, mss.rm (a tile, row by row, a row stride); mzero (an M register or the
  accumulator); mmulacc (.2d: Acc += A x B, int8 x int8 -> int32); mmov.m.a (the accumulator
  into an M register group). The CSRs amenlen (4), ameudsz (8), amestype, ameown, amefflags,
  amexsat, amestatus. The layer's bias and requantization (TFLite's rounding doubling high
  multiply and rounding shift) stay on the core: AME's element-wise operations are not shown
  to match them bit for bit.
- **Encodings:** the snapshot's where it fixes them (major opcode 0x2B, its funct7 and
  selector values); ours where it leaves placeholders (funct3). One YAML of the profile's
  instructions (with the first chunk that decodes them) generates the core's decode constants
  and the programs' intrinsics, as cfg/mig6_csr.yaml does for the CSRs; the generated code
  reads as written by hand. Programs use the intrinsics (`.insn` inline assembly): the
  compilers do not know AME.

## Where the engine sits

One engine per core, in each PE (a dedicated backend: ame.acquire is always granted; the
ownership instructions stay, so a later PE with two cores can share its engine by turns).

```
  Mig6Pe
    Mig6Core --command (insn, rs1, rs2)--> AME engine: 16 M registers (4x4 int8),
             <--result (retired, rd value)--            a 4x4 MAC array = the accumulator,
                                                        in-order control
    local memory <-- one more requester: core data > I-cache misses > engine >
                     DMA writes > DMA reads (fixed priority, ReqMux)
```

- **Memory:** the engine reads and writes the PE's local memory only, through its own input
  of the local memory's ReqMux, below the core and its I-cache, above the DMA (the computation
  waits for no background transfer). Its writes pass the local exclusive monitor. Tiles in the
  shared memory come into local memory by the DMA first.
- **Inside:** in order first, one command at a time. A decoupled engine (a load queue and a
  scoreboard, loads overlapping the multiplies) is a later step, when measured; the protocol
  below does not change with it.

## The protocol between the core and the engine

- **The core decodes, the engine executes.** The core recognizes opcode 0x2B and the profile's
  instructions and forwards them; anything else (an encoding outside the profile, an
  unimplemented register) is an illegal instruction, trapped at the core. The engine never
  rejects.
- **One ordered command stream** (a CV-X-IF subset: OpenHW's core-to-coprocessor interface):
  each command is the instruction and the values of the registers it reads, sent in program
  order on valid/ready with an id; commit is always "do it" (a command leaves only when it
  can no longer be cancelled); every command gets exactly one result, the engine's report that
  it retired it, with a value when it writes rd. Not used: the accept/reject negotiation, the
  compressed interface, a memory interface, more than one hart.
- **Fire and forget:** the core sends a command and goes on.
- **Context through the stream:** msettyp, asettyp and the CSR writes travel as commands, so
  each command sees the configuration written before it.
- **One counter, sent minus retired** (a counting barrier):
  - while it is not 0, the core's own loads, stores and LR/SC to the local memory wait (the
    interlock: an engine store is seen by a later core load, a buffer the engine has still to
    read is not overwritten by a later core store); compute, further commands, accesses to
    the shared memory and the devices, the DMA and instruction fetch do not wait;
  - FENCE, and a read of the engine's state, wait until it is 0 (the full barrier);
  - so AME's ordering holds (its memory instructions follow RVWMO, "appear to execute in
    program order on the local hart"), coarser than it requires, without fences in programs.
- **Precise faults by the core:** before it sends mls or mss the core checks the tile's rows
  (base, stride) lie in the local memory and are aligned; a bad one traps at the instruction
  and the command is not sent. The engine reports no faults (an unsupported datatype sets
  amestatus.UN, AME's own rule).
- **Values for rd:** the core answers amenlen, ameudsz, ameown and ame.acquire itself; for the
  datatypes (mgettyp, agettyp), amestype and the engine's flags it waits until the counter is
  0, then the engine returns the value (programs know the types they set: these reads are
  rare).

## The benchmarks

- **fc_layer, batch 1** (the Mig6 benchmark as it is): a matrix-vector product, where an N x N
  engine uses 1/N of its multipliers; reported, not tuned for.
- **The batched layer** (new, fixed once defined): fc_layer's 16 x 64 int8 layer and
  requantization on a batch of 4 inputs, a matrix-matrix product. Per PE 16 k-steps, each two
  tile loads and one mmulacc. Layout in the shared memory: the weights packed as 4x4 tiles of
  16 bytes (as inference libraries pack weights at model load), the inputs k-major (for each k
  the 4 batch values together, the layout a layer's output tile has): 4 line reads a k-step.
  As fc_layer_dma: hart 0 makes the data, computes the C reference and stores the data; every
  PE fetches its part by DMA; the engine computes its 4x4 int32 tile; the core adds the biases
  and requantizes; hart 0 checks all 64 outputs bit for bit.

## The chunks

1. The 4x4 MAC array (rtl/lib, behave and struct, a test): its area and longest path in the
   sky130 flow, against the estimate.
2. The engine (rtl/design/mig6 or rtl/lib): M registers, the array as Acc0, in-order control,
   the command and result ports, the local-memory requester; a test against a C model of the
   profile.
3. The YAML of the profile's instructions and its generator: decode constants, intrinsics.
4. Mig6Core: decode, the command port, the counter (interlock, FENCE), the address checks, the
   answers for rd.
5. Mig6Pe: the engine, its ReqMux input; Mig6's tests unchanged.
6. The batched benchmark: plain C, then the engine; both benchmarks measured.

## Not in this profile

Element-wise, bitwise, compare, permute and math instructions; transposed multiplies; column-
major, strided-transposed and whole-register loads and stores; reductions; types other than
int8 and int32; more accumulators; sharing an engine across PEs; tiles over the network; a
decoupled engine. Each comes back when a measured case asks for it.
