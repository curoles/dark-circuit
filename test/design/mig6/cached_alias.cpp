// The cached alias of the shared memory (the region shared_cached: the same RAM as shared,
// cacheable; its address translated to shared's at the PE's network interface), on every PE
// of TbMig6. The bulk-synchronous way of rtl/design/mig6/README.md, "Ways to cache shared
// data":
//   1. hart 0 writes a table of words through shared (uncached); barrier;
//   2. every hart reads it through shared_cached twice: the first pass misses (each line one
//      read burst over the network), the second hits; both must see hart 0's words; barrier;
//   3. hart 0 writes new words through shared; barrier;
//   4. every hart reads through shared_cached again: every word must be the old one, a stale
//      copy (nothing else uses the D-cache here, so the lines of step 2 are all still in it:
//      the proof that the alias is cached; programs must not rely on it, the rules say
//      invalidate first); then cbo_inval_range over the table and a third read, which must
//      see the new words; barrier;
//   5. LR/SC across the two windows, harts 0 and 1, on one word: an lr.w and an sc.w with
//      nothing between must store (through either window); an lr.w through one window, a
//      store by hart 1 through the other, a barrier, then the sc.w must fail (the exclusive
//      monitor sees one address per byte: shared's).
// Barriers are mig6::ShmemAmoAddBarrier on a counter in shared (its amoadd is a write to
// another word: no reservation of the LR/SC word ends by it). Prints the cycles of the
// passes and the stale words, "cached_alias: hart <h> ...", and exits with 0; prints what
// differs and exits with 1, or with 2 when a barrier's wait ends without every hart. The
// cycles are of a loop that only copies the table into the local memory (compared after).
//
// @author    Igor Lesik
// @copyright 2026 Igor Lesik, MIT License

#include <stdint.h>

#include "mig6/mig6_config.h"
#include "mig6/mig6_csr_ops.hpp"
#include "mig6/mig6_pma.hpp"
#include "mig6/mig6_shmem_amo_add_barrier.hpp"
#include "tprintf.h"

extern "C" {
#include "drivers/cbo.h"
}

using namespace mig6;

namespace {

constexpr uint32_t N_HARTS  = 4;                // TbMig6's PEs (Mig6NocPkg::N_PES)
constexpr uint32_t COUNT_AT = 0x00;             // the barrier's counter (through shared)
constexpr uint32_t LRSC_AT  = 0x40;             // the LR/SC word
constexpr uint32_t TABLE_AT = 0x100;            // the table, N_WORDS words
constexpr uint32_t N_WORDS  = 32;               // 128 bytes: 16 lines, in the D-cache's 1 KiB
constexpr uint32_t WAIT     = 20000;            // clocks a hart waits at a barrier
constexpr uint32_t SC_VAL   = 0x5c5c5c5cu;      // what an SC stores
constexpr uint32_t OTHER    = 0xd0d0d0d0u;      // what hart 1 stores between LR and SC

static_assert(pma::shared::atomics && !pma::shared::cacheable,
              "the barrier's counter at the memory, by AMOs");
static_assert(pma::shared_cached::cacheable && pma::shared_cached::reservable &&
                  pma::shared_cached::size == pma::shared::size,
              "shared_cached: a cacheable window onto shared, LR/SC allowed");
static_assert(TABLE_AT % MIG6_CBO_BLOCK_SIZE == 0 && (4 * N_WORDS) % MIG6_CBO_BLOCK_SIZE == 0,
              "the table is whole cache blocks: an inval drops no other data");

constexpr uint32_t first(uint32_t i) { return 0xa1000000u | i; }      // step 1's words
constexpr uint32_t second(uint32_t i) { return 0xb2000000u | (i * 3); } // step 3's

volatile uint32_t* uncached(uint32_t offset) { return pma::shared::at<uint32_t>(offset); }
volatile uint32_t* cached(uint32_t offset) { return pma::shared_cached::at<uint32_t>(offset); }

uint32_t lr_w(volatile uint32_t* p)
{
    uint32_t v;
    __asm__ volatile("lr.w %0, (%1)" : "=r"(v) : "r"(p) : "memory");
    return v;
}

uint32_t sc_w(volatile uint32_t* p, uint32_t v)
{
    uint32_t r;
    __asm__ volatile("sc.w %0, %2, (%1)" : "=&r"(r) : "r"(p), "r"(v) : "memory");
    return r;
}

// Reads the table through shared_cached into the local memory (timed: the cycles), then
// counts the words that differ from want(i).
template <typename F>
uint32_t read_table(F want, uint32_t& cycles)
{
    uint32_t       words[N_WORDS];
    uint32_t       wrong = 0;
    const uint32_t start = csr::cycle::read();
    for (uint32_t i = 0; i < N_WORDS; i++)
        words[i] = *cached(TABLE_AT + 4 * i);
    cycles = csr::cycle::read() - start;
    for (uint32_t i = 0; i < N_WORDS; i++)
        if (words[i] != want(i))
            wrong++;
    return wrong;
}

}   // namespace

// extern "C": crt0.S calls main (freestanding, its name would be mangled).
extern "C" int main()
{
    ShmemAmoAddBarrier bar(uncached(COUNT_AT), N_HARTS);
    const uint32_t     hart = csr::mhartid::read();
    int                bad  = 0;
    uint32_t           miss_cycles, hit_cycles, stale_cycles, inval_cycles;

    auto sync = [&]() {
        if (bar.wait(WAIT))
            return true;
        tprintf("cached_alias: hart %u gave up at a barrier, %u of %u arrived\n", hart,
                bar.arrived(), N_HARTS);
        return false;
    };

    // 1. The first words, through shared.
    if (hart == 0)
        for (uint32_t i = 0; i < N_WORDS; i++)
            *uncached(TABLE_AT + 4 * i) = first(i);
    if (!sync())
        return 2;

    // 2. Read twice through shared_cached: misses, then hits.
    const uint32_t wrong_miss = read_table(first, miss_cycles);
    const uint32_t wrong_hit  = read_table(first, hit_cycles);
    if (wrong_miss != 0 || wrong_hit != 0) {
        tprintf("cached_alias: hart %u reads %u and %u words wrong, %u then %u cycles\n", hart,
                wrong_miss, wrong_hit, miss_cycles, hit_cycles);
        bad++;
    }
    if (!sync())
        return 2;

    // 3. The second words, through shared.
    if (hart == 0)
        for (uint32_t i = 0; i < N_WORDS; i++)
            *uncached(TABLE_AT + 4 * i) = second(i);
    if (!sync())
        return 2;

    // 4. Stale copies (all: the lines are cached), then cbo.inval and the second words.
    const uint32_t stale = read_table(second, stale_cycles);
    cbo_inval_range(cached(TABLE_AT), 4 * N_WORDS, MIG6_CBO_BLOCK_SIZE);
    const uint32_t wrong_inval = read_table(second, inval_cycles);
    if (stale != N_WORDS || wrong_inval != 0) {
        tprintf("cached_alias: hart %u: %u of %u words stale, %u wrong after cbo.inval\n",
                hart, stale, N_WORDS, wrong_inval);
        bad++;
    }
    if (!sync())
        return 2;

    // 5. LR/SC across the windows (harts 0 and 1; the others keep to the barriers).
    // a. Nothing between: the SC stores, through either window.
    if (hart == 0) {
        lr_w(cached(LRSC_AT));
        const uint32_t r_cached = sc_w(cached(LRSC_AT), SC_VAL);
        lr_w(uncached(LRSC_AT));
        const uint32_t r_uncached = sc_w(uncached(LRSC_AT), SC_VAL + 1);
        if (r_cached != 0 || r_uncached != 0 || *uncached(LRSC_AT) != SC_VAL + 1) {
            tprintf("cached_alias: hart 0 lone SC %u %u, word %08x\n", r_cached, r_uncached,
                    *uncached(LRSC_AT));
            bad++;
        }
    }
    // b. LR through one window, hart 1's store through the other, then the SC fails.
    for (int through_cached = 1; through_cached >= 0; through_cached--) {
        volatile uint32_t* mine   = through_cached ? cached(LRSC_AT) : uncached(LRSC_AT);
        volatile uint32_t* theirs = through_cached ? uncached(LRSC_AT) : cached(LRSC_AT);
        if (hart == 0)
            lr_w(mine);
        if (!sync())
            return 2;
        if (hart == 1)
            *theirs = OTHER + through_cached;
        if (!sync())
            return 2;
        if (hart == 0) {
            const uint32_t r = sc_w(mine, SC_VAL);
            if (r == 0 || *uncached(LRSC_AT) != OTHER + through_cached) {
                tprintf("cached_alias: hart 0 SC %u after a store through the other window"
                        " (LR %s), word %08x\n", r, through_cached ? "cached" : "uncached",
                        *uncached(LRSC_AT));
                bad++;
            }
        }
    }

    tprintf("cached_alias: hart %u miss %u, hit %u, stale %u of %u (%u), inval %u cycles\n",
            hart, miss_cycles, hit_cycles, stale, N_WORDS, stale_cycles, inval_cycles);
    return bad == 0 ? 0 : 1;
}
