// The int8 layer of fc_layer.cpp on the four PEs of TbMig6, its data read by each PE's kernel
// straight from the shared memory through the cached alias (step A1d, rtl/design/mig6/README.md;
// kb rtl/design/mig6/cached_alias): the third way to bring the weights, beside fc_layer's data
// made in place and fc_layer_dma's DMA. A round: hart 0 makes the data (fc_data.hpp) and
// computes the whole layer alone (the reference, one PE's cycles), then stores the input,
// the weights and the biases to the shared memory through shared (uncached), in
// fc_layer_dma's layout; a barrier; every hart drops its cached copies of its part
// (cbo_inval_range: the input, its 4 rows of weights, its 4 biases; hart 0 wrote new data)
// and computes its 4 outputs with the kernel's operands in shared_cached, so each line comes
// into the D-cache on its first use, one read burst; stores them to the shared memory (one
// word); a barrier; hart 0 compares the 16 outputs with its reference, bit for bit. Every
// hart prints its invalidation's and its compute's cycles (the compute with the misses);
// hart 0 prints one PE's cycles against four PEs' with the fetch (from the first barrier to
// the second, its view). Exit 0 when every output agrees, 1 at a mismatch, 2 when a
// barrier's wait ends without every hart.
//
// @author    Igor Lesik
// @copyright 2026 Igor Lesik, MIT License

#include <stdint.h>

#include "mig6/mig6_config.h"
#include "mig6/mig6_csr_ops.hpp"
#include "mig6/mig6_pma.hpp"
#include "mig6/mig6_shmem_amo_add_barrier.hpp"
#include "tprintf.h"

#include "fc_data.hpp"

extern "C" {
#include "drivers/cbo.h"
}

using namespace mig6;

namespace {

constexpr uint32_t N_HARTS  = 4;                // TbMig6's PEs (Mig6NocPkg::N_PES)
constexpr uint32_t ROWS     = INT8_N / N_HARTS; // a PE's outputs
constexpr uint32_t Y_AT     = 0x00;             // the outputs: hart h's word at Y_AT + 4 h
constexpr uint32_t COUNT_AT = 0x40;             // the barriers' counter
constexpr uint32_t X_AT     = 0x100;            // the layer in the shared memory: the input,
constexpr uint32_t W_AT     = X_AT + INT8_K;    //   the weights (row n at W_AT + INT8_K n),
constexpr uint32_t BIAS_AT  = W_AT + INT8_N * INT8_K;      // the biases
constexpr uint32_t WAIT     = 100000;           // clocks a hart waits at a barrier
constexpr uint32_t BLOCK    = MIG6_CBO_BLOCK_SIZE;

static_assert(INT8_N % N_HARTS == 0 && ROWS == 4, "four rows a PE: one word of outputs");
static_assert(Y_AT + 4 * N_HARTS <= COUNT_AT && COUNT_AT + 4 <= X_AT, "the words apart");
static_assert(INT8_K % 4 == 0 && BIAS_AT + 4 * INT8_N <= pma::shared::size, "the layer fits");
static_assert(pma::shared_cached::cacheable && pma::shared_cached::size == pma::shared::size,
              "shared_cached: a cacheable window onto shared");
static_assert(X_AT % BLOCK == 0 && W_AT % BLOCK == 0 && BIAS_AT % BLOCK == 0 &&
                  (ROWS * INT8_K) % BLOCK == 0 && (4 * ROWS) % BLOCK == 0,
              "a PE's part is whole cache blocks: an inval drops no other data");

int8_t y_ref[INT8_N];                   // hart 0: the whole layer alone
int8_t y[INT8_N];                       // this hart's rows

// n bytes (whole words) from local src to the shared memory at offset, by stores (uncached).
void store_shared(uint32_t offset, const void* src, uint32_t n)
{
    const uint32_t* s = static_cast<const uint32_t*>(src);
    for (uint32_t i = 0; i < n / 4; i++)
        *pma::shared::at<uint32_t>(offset + 4 * i) = s[i];
}

// The layer's operands in the cached alias (pointers for the kernel: loads through the D-cache).
template <typename T>
const T* cached(uint32_t offset)
{
    return reinterpret_cast<const T*>(pma::shared_cached::base + offset);
}

}   // namespace

// extern "C": crt0.S calls main (freestanding, its name would be mangled).
extern "C" int main()
{
    ShmemAmoAddBarrier bar(pma::shared::at<uint32_t, COUNT_AT>(), N_HARTS);
    const uint32_t     hart  = csr::mhartid::read();
    const uint32_t     first = ROWS * hart;
    int                bad   = 0;

    for (int r = 0; r < FC_ROUNDS; r++) {
        uint32_t one = 0;
        if (hart == 0) {
            make_data();
            const uint32_t t = csr::cycle::read();
            int8_fc_ref(x, w, bias, &FC_QUANTS[r], y_ref);
            one = csr::cycle::read() - t;
            store_shared(X_AT, x, sizeof x);
            store_shared(W_AT, w, sizeof w);
            store_shared(BIAS_AT, bias, sizeof bias);
        }
        if (!bar.wait(WAIT))
            return 2;

        // Hart 0 wrote new data: drop my part's copies, then compute from the alias.
        const uint32_t t0 = csr::cycle::read();
        cbo_inval_range(cached<int8_t>(X_AT), INT8_K, BLOCK);
        cbo_inval_range(cached<int8_t>(W_AT + first * INT8_K), ROWS * INT8_K, BLOCK);
        cbo_inval_range(cached<int32_t>(BIAS_AT + 4 * first), 4 * ROWS, BLOCK);
        const uint32_t t1 = csr::cycle::read();
        int8_fc_ref_rows(cached<int8_t>(X_AT), cached<int8_t>(W_AT), cached<int32_t>(BIAS_AT),
                         &FC_QUANTS[r], y, static_cast<int>(first), static_cast<int>(ROWS));
        const uint32_t t2 = csr::cycle::read();
        uint32_t out = 0;
        for (uint32_t i = 0; i < ROWS; i++)
            out |= static_cast<uint32_t>(static_cast<uint8_t>(y[first + i])) << (8 * i);
        *pma::shared::at<uint32_t>(Y_AT + 4 * hart) = out;
        if (!bar.wait(WAIT))
            return 2;
        const uint32_t t3 = csr::cycle::read();
        tprintf("fc_cached: round %d hart %u rows %u..%u: inval %u, compute %u cycles\n", r,
                hart, first, first + ROWS - 1, t1 - t0, t2 - t1);
        if (hart != 0)
            continue;
        for (uint32_t h = 0; h < N_HARTS; h++) {
            const uint32_t got = *pma::shared::at<uint32_t>(Y_AT + 4 * h);
            for (uint32_t i = 0; i < ROWS; i++) {
                const int8_t v = static_cast<int8_t>(got >> (8 * i));
                if (v != y_ref[ROWS * h + i]) {
                    tprintf("fc_cached: round %d output %u is %d, expected %d\n", r,
                            ROWS * h + i, v, y_ref[ROWS * h + i]);
                    bad = 1;
                }
            }
        }
        const uint32_t four = t3 - t0;
        tprintf("fc_cached: round %d: one PE %u cycles, four PEs with the fetch %u cycles, "
                "speedup %u.%02u\n", r, one, four, one / four, (100 * one / four) % 100);
    }
    return bad;
}
