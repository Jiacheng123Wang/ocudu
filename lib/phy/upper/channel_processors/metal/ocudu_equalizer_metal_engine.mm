// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "ocudu_equalizer_metal_engine.h"
#include "ocudu_metal_burst.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "ocudu_metal_queue.h"

#include "ocudu/ocudulog/ocudulog.h"
#include "ocudu/phy/phy_pipeline_crossings.h"
#include "ocudu/support/macos_compat.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

/// \brief Declares this module as audited for the crossing count.
///
/// The equalizer's two inputs are device-fed on the lane route - ch_re_source()/ch_est_source() are
/// incremented AT the branch points, and on air they read device=10098 host=0 and device=10098
/// staged=0 - and its host -> device writes are the two table builders, both counted. The zero-copy
/// fallback does not run: the shared wrap accounting reports 0 failures and 0 misaligned on air.
struct equalizer_crossing_declaration {
  equalizer_crossing_declaration() { ocudu::phy_pipeline_crossings::declare_reporter("equalizer"); }
} equalizer_crossing_declaration_instance;

} // namespace
#include <vector>

#ifndef OCUDU_LANE_METALLIB_PATH
#define OCUDU_LANE_METALLIB_PATH "ocudu_lane.metallib"
#endif

using namespace ocudu;

namespace ocudu {
namespace metal {

namespace {

// ---- Process-wide dispatch/wait statistics (same accounting as the other engines) ----
#if defined(OCUDU_METAL_STATS)
struct eq_stats_t {
  std::atomic<uint64_t> commits{0};
  std::atomic<uint64_t> waits{0};
  std::atomic<uint64_t> in_flight{0};
  std::atomic<uint64_t> in_flight_max{0};
};
static eq_stats_t& eq_stats()
{
  static eq_stats_t s;
  return s;
}
static void eq_stats_commit()
{
  eq_stats_t& s = eq_stats();
  s.commits.fetch_add(1, std::memory_order_relaxed);
  const uint64_t nf = s.in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
  uint64_t       prev = s.in_flight_max.load(std::memory_order_relaxed);
  while (nf > prev && !s.in_flight_max.compare_exchange_weak(prev, nf, std::memory_order_relaxed)) {
  }
}
static void eq_stats_wait()
{
  eq_stats_t& s = eq_stats();
  s.waits.fetch_add(1, std::memory_order_relaxed);
  s.in_flight.fetch_sub(1, std::memory_order_acq_rel);
}
static void eq_stats_report()
{
  const eq_stats_t& s = eq_stats();
  std::fprintf(stderr,
               "[metal_stats] equalizer commits=%llu waits=%llu max_in_flight=%llu (synchronous "
               "path only; deferred group dispatches are counted by [metal_stats] burst)\n",
               static_cast<unsigned long long>(s.commits.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.waits.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.in_flight_max.load(std::memory_order_relaxed)));
}
#else
static void eq_stats_commit() {}
static void eq_stats_wait() {}
#endif // OCUDU_METAL_STATS

/// Batch diagnostics of the deferred burst (see equalizer_metal_engine::batch_diag). Kept in every
/// build: the counters cost a few relaxed increments per flush and are the only way to tell a group
/// that fell back to one dispatch per symbol from one that was batched.
/// \brief dev doc 6.44 (V1): which DISPATCH SITE the equalizer's dispatches come from.
///
/// Why it exists: the hop's fused command buffer carries ~12 dispatches (measured on `p27`: 1,735,995
/// dispatches over 144,655 hops = 12.0/hop, of which the `stage::equalizer` counter takes 9.0), and its GPU
/// window is ~613 us while the arithmetic inside it is estimated at ~150 us. `stage::equalizer` lumps FOUR
/// different kernels together (the two gathers, the table build and the equalize itself), so "the equalizer is
/// 9 dispatches per hop" cannot say WHICH one to merge - the same blindness the `busy split` had before the
/// stages were separated. These counters are the per-SITE split: a dispatch is expensive because of its LAUNCH
/// latency (a single-threadgroup dispatch costs ~12 us of window even when its arithmetic is under a
/// microsecond, dev doc 6.29/6.30), so the site that issues one dispatch per symbol is the one to batch.
struct eq_site_diag_t {
  std::atomic<uint64_t> ch_gather{0};   // eq_build_gather_on_device: the per-(rb, symbol) channel gather
  std::atomic<uint64_t> y_gather{0};    // eq_encode_gather_dispatch: the received-symbol gather
  std::atomic<uint64_t> y_direct{0};    // eq_flush_hook: the received symbols are READ IN THE GRID (no gather)
  std::atomic<uint64_t> y_batch{0};     // eq_encode_batch_dispatch: the batched received-symbol path
  /// eq_encode_fused_dispatch (metal_kernel_fusion M1): the fused equalizer + demapper dispatches. The
  /// count that says the fused route is the one a leg actually ran - a group it never reached would
  /// otherwise look exactly like a group whose knobs did nothing.
  std::atomic<uint64_t> y_fused{0};     // eq_encode_fused_dispatch: equalization AND soft bits, one dispatch
  std::atomic<uint64_t> run{0};         // enqueue_burst_batch_at: ONE dispatch per run of symbols
  std::atomic<uint64_t> single{0};      // enqueue_burst: one dispatch for one symbol (the sync path)
};

eq_site_diag_t& eq_site_diag()
{
  static eq_site_diag_t* s = new eq_site_diag_t(); // leaked on purpose, like the other reports
  return *s;
}

struct eq_batch_diag_t {
  std::atomic<uint64_t> flushes{0};
  std::atomic<uint64_t> symbols{0};
  std::atomic<uint64_t> runs{0};
  std::atomic<uint64_t> batched_runs{0};
  std::atomic<unsigned> max_run{0};
  std::atomic<const char*> first_break{nullptr};
};

eq_batch_diag_t& eq_batch_diag()
{
  // Deliberately leaked: this is reported while other static destructors may already have run.
  static eq_batch_diag_t* s = new eq_batch_diag_t();
  return *s;
}

/// \brief Why a gathered run did NOT read the grid in place (dev doc 6.47 variant A).
///
/// One counter per reason, because the pre-registration of the change says what a counterexample
/// MEANS: "the entries of this symbol skip grid subcarriers". Without the split, a leg that saves
/// nothing says only "the condition did not hold", and the next step would be another leg to find
/// out which clause of a five-clause predicate failed.
enum class eq_direct_miss : unsigned {
  disabled = 0, ///< The knob turned the direct path off (OCUDU_EQ_DIRECT_GRID=0): the A/B arm.
  ports,        ///< The run has more than one receive port: y is [port][re] and the grid is not.
  stride,       ///< The grid is not a contiguous run of subcarriers (grid.subc_stride != 1).
  len,          ///< A symbol of the run does not hold exactly the run's number of entries.
  holes,        ///< A symbol's entries skip grid subcarriers (allocation gap or DM-RS comb).
  start,        ///< The symbols of the run do not start at one subcarrier / are not consecutive.
  bounds,       ///< The run would read past the grid's subcarriers or symbols.
  nobuf,        ///< The grid storage could not be wrapped as one Metal buffer.
  count
};

#if defined(OCUDU_METAL_STATS)
/// \brief The name of a miss reason, spelled as the [metal_stats] eq_direct line prints it.
///
/// Reported only, and only under the stats probe: it exists for the line below and would be an unused
/// static function in a build with the probe off (which is -Werror here).
static const char* eq_direct_miss_name(eq_direct_miss reason)
{
  switch (reason) {
    case eq_direct_miss::disabled:
      return "disabled";
    case eq_direct_miss::ports:
      return "ports";
    case eq_direct_miss::stride:
      return "stride";
    case eq_direct_miss::len:
      return "len";
    case eq_direct_miss::holes:
      return "holes";
    case eq_direct_miss::start:
      return "start";
    case eq_direct_miss::bounds:
      return "bounds";
    case eq_direct_miss::nobuf:
      return "nobuf";
    case eq_direct_miss::count:
      break;
  }
  return "?";
}
#endif // OCUDU_METAL_STATS

/// Counters of the direct-grid path (see eq_direct_miss).
struct eq_direct_diag_t {
  std::atomic<uint64_t> direct{0};   ///< Runs whose equalization read the grid where it was written.
  std::atomic<uint64_t> gathered{0}; ///< Runs that still went through the gather dispatch.
  std::atomic<uint64_t> miss[static_cast<unsigned>(eq_direct_miss::count)];

  eq_direct_diag_t()
  {
    for (auto& m : miss) {
      m.store(0, std::memory_order_relaxed);
    }
  }
};

eq_direct_diag_t& eq_direct_diag()
{
  // Deliberately leaked, like the other reports (read at exit, after other destructors may have run).
  static eq_direct_diag_t* s = new eq_direct_diag_t();
  return *s;
}

/// Records why a gathered run kept its gather dispatch.
void eq_direct_note_miss(eq_direct_miss reason)
{
  eq_direct_diag().miss[static_cast<unsigned>(reason)].fetch_add(1, std::memory_order_relaxed);
}

/// Records the first predicate that stopped a run from extending.
void eq_batch_note_break(const char* reason)
{
  const char* expected = nullptr;
  eq_batch_diag().first_break.compare_exchange_strong(expected, reason, std::memory_order_relaxed);
}

/// Raises the recorded longest run to \p run.
void eq_batch_note_run(unsigned run)
{
  unsigned prev = eq_batch_diag().max_run.load(std::memory_order_relaxed);
  while ((run > prev) &&
         !eq_batch_diag().max_run.compare_exchange_weak(prev, run, std::memory_order_relaxed)) {
  }
}

#if defined(OCUDU_METAL_STATS)
const bool eq_batch_diag_registered = []() {
  std::atexit([]() {
    const eq_batch_diag_t& d = eq_batch_diag();
    const char*            brk = d.first_break.load(std::memory_order_relaxed);
    std::fprintf(stderr,
                 "[metal_stats] eq_batch flushes=%llu symbols=%llu runs=%llu batched=%llu max_run=%u "
                 "first_break=%s sites(ch_gather=%llu y_gather=%llu y_batch=%llu y_fused=%llu run=%llu single=%llu)\n",
                 static_cast<unsigned long long>(d.flushes.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(d.symbols.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(d.runs.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(d.batched_runs.load(std::memory_order_relaxed)),
                 d.max_run.load(std::memory_order_relaxed),
                 (brk == nullptr) ? "none" : brk,
                 static_cast<unsigned long long>(eq_site_diag().ch_gather.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(eq_site_diag().y_gather.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(eq_site_diag().y_batch.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(eq_site_diag().y_fused.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(eq_site_diag().run.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(eq_site_diag().single.load(std::memory_order_relaxed)));
    // The direct-grid split of the received-symbol path (dev doc 6.47 variant A): how many runs read
    // the grid in place and, for the ones that did not, which clause of the predicate stopped them.
    const eq_direct_diag_t& g = eq_direct_diag();
    std::fprintf(stderr, "[metal_stats] eq_direct sites(y_direct=%llu y_gather=%llu) miss(",
                 static_cast<unsigned long long>(g.direct.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g.gathered.load(std::memory_order_relaxed)));
    for (unsigned i = 0; i != static_cast<unsigned>(eq_direct_miss::count); ++i) {
      std::fprintf(stderr,
                   "%s%s=%llu",
                   (i == 0) ? "" : " ",
                   eq_direct_miss_name(static_cast<eq_direct_miss>(i)),
                   static_cast<unsigned long long>(g.miss[i].load(std::memory_order_relaxed)));
    }
    std::fprintf(stderr, ")\n");
  });
  return true;
}();
#endif // OCUDU_METAL_STATS

struct eq_resources_t {
  id<MTLDevice>               device         = nil;
  id<MTLCommandQueue>         queue          = nil;
  id<MTLComputePipelineState> pipeline       = nil;
  id<MTLComputePipelineState> pipeline_batch = nil;
  /// Reads the equalizer's received symbols off the device resource grid (see gather_binding).
  id<MTLComputePipelineState> pipeline_gather = nil;
  /// Builds the gather tables on the device (batch 5e: eq_build_gather).
  id<MTLComputePipelineState> pipeline_build_gather = nil;
  /// \brief The FUSED equalizer + demapper (metal_kernel_fusion M1): grid and weights in, LLRs out, one
  /// dispatch, the equalized symbol and its noise never leaving the registers.
  ///
  /// Loaded OPTIONALLY, and what makes the fused route offerable at all: a metallib that predates the
  /// kernel simply keeps every caller on the two-stage route (see supports_fused()), which is a
  /// property the route predicate can read BEFORE a group is committed to it. That matters because
  /// the fused route has no second chance - the demapper is not called for its symbols.
  id<MTLComputePipelineState> pipeline_fused = nil;
};

/// Per-symbol element strides handed to equalize_mxn_batch(); must match struct equalize_strides in
/// the shader source. h_starts is the run's own per-symbol starts in h (batch 5f) and y_starts the same for
/// the received symbols (dev doc 6.58) - both carried here rather than uploaded as Metal buffers, so a run
/// whose symbols are not evenly spaced costs nothing to encode.
static constexpr unsigned eq_max_run_symbols = 14; // MAX_NSYMB_PER_SLOT
struct eq_strides_t {
  unsigned nof_symbols;
  unsigned h_stride;
  unsigned eq_stride;
  unsigned nv_stride;
  unsigned h_starts[eq_max_run_symbols];
  unsigned y_starts[eq_max_run_symbols];
};
static_assert(sizeof(eq_strides_t) == 4 * sizeof(unsigned) + 2 * eq_max_run_symbols * sizeof(unsigned),
              "eq_strides_t must match the MSL equalize_strides declaration");
static eq_resources_t& eq_resources()
{
  static eq_resources_t r;
  return r;
}

static std::mutex& eq_resources_mutex()
{
  static std::mutex m;
  return m;
}

/// \brief The LANE's shader library, which this engine shares with the estimator and the demapper.
///
/// One library for the whole DFT-grid -> LLR segment (metal_kernel_fusion M3): the kernels of all
/// three engines travel in ocudu_lane.metallib, so there is one file to keep in sync, one load, and
/// no way for a kernel to be missing from the library one engine happens to open.
NSString* resolve_eq_metallib_path()
{
  NSMutableArray<NSString*>* candidates = [NSMutableArray arrayWithCapacity:3];
  [candidates addObject:[NSString stringWithUTF8String:OCUDU_LANE_METALLIB_PATH]];
  NSArray<NSString*>* args = [[NSProcessInfo processInfo] arguments];
  if (args.count > 0) {
    [candidates addObject:[[args[0] stringByDeletingLastPathComponent]
                              stringByAppendingPathComponent:@"ocudu_lane.metallib"]];
  }
  [candidates addObject:[[[NSFileManager defaultManager] currentDirectoryPath]
                            stringByAppendingPathComponent:@"ocudu_lane.metallib"]];
  NSFileManager* fm = [NSFileManager defaultManager];
  for (NSString* path in candidates) {
    if ([fm fileExistsAtPath:path]) {
      return path;
    }
  }
  return nil;
}

// Must match equalize_params in ocudu_equalizer.metal.
struct equalize_params_t {
  uint32_t nof_re;
  uint32_t nof_ports;
  uint32_t nof_layers;
  uint32_t algo;
  float    noise_var;
  float    tx_scaling;
  float    h_scaling;
  /// First element of the channel estimates, in cbf16_t elements (see ch_est_binding).
  uint32_t h_offset;
  /// Elements between two consecutive transmission layers.
  uint32_t h_layer_stride;
};

/// Bytes the kernel may read from a channel-estimate binding: its offset plus every port and layer
/// it holds, stride included.
static size_t ch_est_binding_bytes(const equalizer_metal_engine::ch_est_binding& h,
                                   unsigned                                      nof_ports,
                                   unsigned                                      nof_layers,
                                   unsigned                                      nof_re)
{
  const size_t stride = (h.layer_stride != 0) ? h.layer_stride : nof_re;
  return (static_cast<size_t>(h.offset) + static_cast<size_t>(nof_ports) * nof_layers * stride) * sizeof(cbf16_t);
}

/// Bytes a gather dispatch may read from the device grid: the whole storage of the view, since the
/// entries it names are spread over every port, symbol and subcarrier of the allocation.
static size_t grid_view_bytes(const resource_grid_device_view& grid)
{
  const size_t elements = static_cast<size_t>(grid.port_stride) * grid.nof_ports;
  return elements * sizeof(cbf16_t);
}

/// Kernel parameters of one dispatch: the binding carries its own layout (see ch_est_binding_bytes).
static equalize_params_t make_params(const equalizer_metal_engine::ch_est_binding& h,
                                     unsigned                                      nof_re,
                                     unsigned                                      nof_ports,
                                     unsigned                                      nof_layers,
                                     bool                                          mmse,
                                     float                                         noise_var,
                                     float                                         tx_scaling,
                                     float                                         h_scaling)
{
  return equalize_params_t{nof_re,
                           nof_ports,
                           nof_layers,
                           mmse ? 1u : 0u,
                           noise_var,
                           tx_scaling,
                           h_scaling,
                           h.offset,
                           (h.layer_stride != 0) ? h.layer_stride : nof_re};
}

// Must match gather_params / gather_tap / gather_entry in ocudu_equalizer.metal.
struct gather_params_t {
  uint64_t grid_base;        // byte offset of grid element 0 of port 0, symbol 0
  uint32_t nof_symbols;      // OFDM symbols of the run
  uint32_t nof_ports;        // receive ports to gather
  uint32_t nof_dest;         // cbf16_t per port run (the dispatch's nof_re)
  uint32_t grid_subc_stride; // elements between two consecutive subcarriers
  uint32_t grid_symb_stride; // elements between two consecutive OFDM symbols
  uint32_t grid_port_stride; // elements between two consecutive ports
  uint32_t first_symbol;     // first symbol of the run within the hop's tap table
};

struct gather_tap_t {
  uint32_t symbol;
  uint32_t offset;
  uint32_t nof_re;
};

struct gather_entry_t {
  uint32_t subc;
  uint32_t dest;
};

/// \brief The plan tables of one gather dispatch, in one allocation.
///
/// The two tables a gather dispatch reads are built from the caller's plan at encode time: one tap
/// per OFDM symbol of the run (its grid symbol, where its entries start, how many there are) and the
/// entries themselves, copied out of the plan. The blob is handed to the flush state, which keeps it
/// alive until the command buffer that reads it completed - the same rule the staged inputs follow.
using gather_tables_t = std::vector<uint8_t>;

/// \brief The two gather tables as DEVICE memory, one pair per engine (batch 5e).
///
/// Page-aligned and wrapped once, because the builder kernel writes them and the gather kernel reads
/// them: they are buffers, not uploads, and the wrap is what makes the two dispatches see one object
/// (Metal orders same-object hazards by itself - see the design doc's note on the batch 5d barriers).
///
/// The length is the MAXIMUM a plan can need, so the buffers never move: one tap per symbol of a slot
/// and one entry per resource element of a 275 PRB allocation. A hop uses the front of both, and the
/// tap table's own offsets say how far.
struct eq_device_tables_t {
  void*         taps_mem       = nullptr;
  void*         entries_mem    = nullptr;
  id<MTLBuffer> taps_buf       = nil;
  id<MTLBuffer> entries_buf    = nil;
  /// Geometry the buffers hold, and whether they hold one at all. NOT cleared per flush: the tables
  /// live in device memory across hops, so a hop with the same geometry reuses them and the builder is
  /// not encoded again.
  ch_gather_desc::geometry_t geometry{};
  bool                       valid = false;
};

/// \brief Whether the gather tables are built on the DEVICE (batch 5e, OCUDU_EQ_DEV_TABLES).
///
/// Unset or non-zero (THE DEFAULT): a hop whose allocation changed is expanded by the eq_build_gather
/// kernel into two buffers of this engine, in the command buffer whose gather reads them, instead of
/// being built and uploaded by the host. Zero keeps the host builder and its upload - the A/B that
/// keeps the two implementations honest on air, and the escape hatch if a geometry ever appears that
/// the device builder refuses.
bool eq_device_tables_enabled()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_EQ_DEV_TABLES");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

struct eq_engine_impl {
  double last_gpu_us = 0.0;
  /// The gather tables this engine builds on the device (batch 5e).
  eq_device_tables_t dev_tables;
  bool   last_call_no_copy = true; // false when any buffer of the last call was copied
  /// Batched group dispatches encoded so far (diagnostics: proves that a group really took the
  /// batched kernel instead of falling back to one dispatch per symbol).
  unsigned batch_dispatches = 0;
  bool   no_copy_fallback_logged = false;
  /// Command buffers committed and not waited for yet. Metal only serializes the *start* of the
  /// command buffers of one queue and lets them overlap, so a wait has to cover every one of them
  /// and not only the newest.
  std::vector<id<MTLCommandBuffer>> outstanding;
  std::unordered_map<const void*, std::pair<id<MTLBuffer>, size_t>> buffer_cache;

  // Batch in progress (nil when no batch is open).
  id<MTLCommandBuffer>         batch_cb  = nil;
  id<MTLComputeCommandEncoder> batch_enc = nil;
  unsigned                     batch_n   = 0;
};

/// One start table per dispatch, freshly allocated.
///
/// The table is small and there is one per run, but it must survive until the command buffer that
/// reads it has executed - and slicing one shared buffer per dispatch with setBuffer:offset: proved
/// unreliable (a dispatch read its neighbour's slice). A dedicated buffer per dispatch removes the
/// offset from the picture entirely; the allocation is a few dozen bytes against a group that
/// already allocates its staging, so the cost is noise next to the dispatch it describes.
/// \brief Content-keyed cache for the two host-built tables the device reads.
///
/// Both are pure functions of the hop's plan and of the symbol layout, so both are the SAME BYTES
/// hop after hop for a given allocation. Building one is a Metal buffer allocation plus an upload, a
/// real host -> device crossing; caching removes it from the steady state, leaving one crossing per
/// DISTINCT table instead of one per dispatch and per hop.
///
/// Keyed by CONTENT, not by the caller's pointer: the plan object is rebuilt every hop, so its
/// address is not a key, but its bytes are. The hit path is a memcmp over host memory - it touches
/// no device buffer and waits on no GPU, which is why count_host_write() is deliberately NOT called
/// on a hit. A hit must leave the crossing count at zero, not "small".
///
/// \note Measuring this needs more than one hop: ul_chain_replay --repeat N is the ruler, because a
///       single-hop replay has a cold cache and cannot tell a cache from no cache at all. That is
///       exactly how the first attempt at this batch failed to show anything.
struct eq_table_cache {
  struct entry {
    std::vector<unsigned char> key;
    id<MTLBuffer>              buf = nil;
  };
  std::vector<entry> entries;
};

eq_table_cache& eq_table_cache_of()
{
  // Thread local: the engines are per-thread. Never destroyed (the contract report runs at exit).
  static thread_local eq_table_cache* c = new eq_table_cache();
  return *c;
}

id<MTLBuffer> eq_cached_table(id<MTLDevice> device, const void* data, size_t bytes)
{
  if ((device == nil) || (data == nullptr) || (bytes == 0)) {
    return nil;
  }
  eq_table_cache&      c = eq_table_cache_of();
  const unsigned char* p = static_cast<const unsigned char*>(data);
  for (const eq_table_cache::entry& e : c.entries) {
    if ((e.key.size() == bytes) && (std::memcmp(e.key.data(), p, bytes) == 0)) {
      return e.buf; // HIT: nothing was written, so nothing is counted.
    }
  }
  // MISS: the crossing - an allocation and an upload into memory the device reads.
  phy_pipeline_crossings::count_host_write_site("equalizer: table uploaded (cache miss)", bytes);
  id<MTLBuffer> buf = [device newBufferWithBytes:data
                                         length:static_cast<NSUInteger>(bytes)
                                        options:MTLResourceStorageModeShared];
  if (buf != nil) {
    eq_table_cache::entry e;
    e.key.assign(p, p + bytes);
    e.buf = buf;
    c.entries.push_back(e);
  }
  return buf;
}

static id<MTLBuffer> eq_make_h_starts(id<MTLDevice> device, const unsigned* starts, unsigned n_run)
{
  if ((device == nil) || (n_run == 0)) {
    return nil;
  }
  // Batch 0: built once per distinct table and reused. The cache keeps a DEDICATED buffer per table,
  // so the correctness fix this function exists for - a dispatch reading its neighbour's slice when
  // one shared buffer was sliced with setBuffer:offset: - is untouched.
  return eq_cached_table(device, starts, static_cast<size_t>(n_run) * sizeof(unsigned));
}

struct wrapped_buffer {
  id<MTLBuffer> buffer = nil;
  NSUInteger    offset = 0;
};

/// Hand the deferred dispatches \p engine accumulated in this thread over to the burst (defined
/// next to the flush state below; the engine destructor only needs the declaration).
void eq_pending_release(void* engine);

/// Compares the device-built gather tables against the host's (OCUDU_EQ_TABLE_CHECK).
void eq_dbg_dump_tables();

/// \brief Bytes from \p ptr to the end of the allocation that contains it (see the demapper's twin).
///
/// Returns SIZE_MAX when the process-wide registry does not describe the pointer, in which case the
/// caller has no bound to apply. The fused route is the one place in this engine that needs it: it
/// reaches a run's later symbols through a byte STRIDE into the caller's LLR buffer, and a stride that
/// walks out of that buffer would be mapped past its end and written silently.
size_t allocation_bytes_left(const void* ptr)
{
  void*  base = nullptr;
  size_t size = 0;
  if (!compat::describe_aligned_allocation(ptr, &base, &size)) {
    return std::numeric_limits<size_t>::max();
  }
  const size_t offset = static_cast<size_t>(static_cast<const char*>(ptr) - static_cast<const char*>(base));
  return (size > offset) ? (size - offset) : 0;
}

/// \brief Length the no-copy mapping of \p ptr must cover for a run whose array reaches \p span bytes.
///
/// The allocation, not the run: the mapping cache only hands a buffer back when the request is
/// covered, so a length that follows one run's geometry re-maps the caller's buffer on the host's
/// hottest cell (the demapper's wrap_length documents the same rule). \p span is the fallback for a
/// pointer the registry does not describe, and a span that does not fit in its own allocation is
/// named once instead of being mapped past the end of the buffer.
size_t wrap_length(const void* ptr, size_t span)
{
  void*  base = nullptr;
  size_t size = 0;
  if (!compat::describe_aligned_allocation(ptr, &base, &size)) {
    return span;
  }
  const size_t offset    = static_cast<size_t>(static_cast<const char*>(ptr) - static_cast<const char*>(base));
  const size_t remaining = (size > offset) ? (size - offset) : 0;
  if (span > remaining) {
    static std::atomic<bool> warned{false};
    bool                     expected = false;
    if (warned.compare_exchange_strong(expected, true)) {
      ocudulog::fetch_basic_logger("PHY").error(
          "Metal equalizer: a fused run reaches {} bytes but only {} bytes are left in the allocation at {}; "
          "the LLR destination of one of its symbols is overstated and the mapping overshoots the buffer",
          span,
          remaining,
          ptr);
    }
    return span;
  }
  return remaining;
}

wrapped_buffer wrap_buffer(eq_engine_impl* engine, const void* ptr, size_t length)
{
  // One buffer object per address for every engine: the stages of the chain write and read the same
  // memory, and Metal only relates accesses through the resource they are bound to (see
  // shared_queue::wrap_no_copy).
  size_t        offset = 0;
  id<MTLBuffer> buf    = metal::shared_queue::wrap_no_copy(metal::shared_queue::device(), ptr, length, &offset);
  if (buf != nil) {
    return wrapped_buffer{buf, static_cast<NSUInteger>(offset)};
  }
  engine->last_call_no_copy = false;
  if (!engine->no_copy_fallback_logged) {
    engine->no_copy_fallback_logged = true;
    ocudulog::fetch_basic_logger("PHY").warning(
        "Metal equalizer: no-copy buffer wrap failed (ptr {} length {} page {}); falling back to a staging copy",
        ptr,
        length,
        compat::page_size());
  }
  return wrapped_buffer{
      [metal::shared_queue::device() newBufferWithBytes:ptr length:length options:MTLResourceStorageModeShared], 0};
}

} // namespace

/// One dispatch's per-symbol estimate starts as its own Metal buffer (see eq_make_h_starts), or nil
/// when the table cannot be created.
static id<MTLBuffer> eq_bind_h_starts(const unsigned* starts, unsigned n_run)
{
  id<MTLBuffer> buf = eq_make_h_starts(metal::shared_queue::device(), starts, n_run);
  if (buf == nil) {
    ocudulog::fetch_basic_logger("PHY").error(
        "Metal equalizer: cannot allocate the per-symbol start table ({} symbols)", n_run);
  }
  return buf;
}

/// One-entry start table of a single-symbol dispatch.
static id<MTLBuffer> bind_one_h_start(unsigned start)
{
  const unsigned one[1] = {start};
  return eq_bind_h_starts(one, 1);
}

equalizer_metal_engine::~equalizer_metal_engine()
{
  // The device-built gather tables against the host's (OCUDU_EQ_TABLE_CHECK): the run has waited for
  // its work by now, which is what makes the comparison meaningful.
  eq_dbg_dump_tables();
  eq_engine_impl* engine = static_cast<eq_engine_impl*>(impl);
  if (engine != nullptr) {
    // Hand the dispatches this engine still had accumulated in this thread over to the burst: every
    // path that reaches wait() flushes them, so a non-empty list means a caller that never waited,
    // and neither the list nor the flush hook may outlive the engine they belong to.
    eq_pending_release(engine);
  }
  delete engine;
  impl = nullptr;
}

bool equalizer_metal_engine::init()
{
#if defined(OCUDU_METAL_STATS)
  static std::once_flag stats_atexit_flag;
  std::call_once(stats_atexit_flag, []() { std::atexit(eq_stats_report); });
#endif

  if (impl == nullptr) {
    impl = new eq_engine_impl();
  }

  std::lock_guard<std::mutex> lock(eq_resources_mutex());
  eq_resources_t& res = eq_resources();
  if (res.device == nil) {
    res.device = MTLCreateSystemDefaultDevice();
    if (res.device == nil) {
      ocudulog::fetch_basic_logger("PHY").error("Metal equalizer: no Metal device available");
      return false;
    }
    res.queue = metal::shared_queue::backend_queue();
    NSString* lib_path = resolve_eq_metallib_path();
    if (lib_path == nil) {
      ocudulog::fetch_basic_logger("PHY").error(
          "Metal equalizer: pre-compiled shader library 'ocudu_lane.metallib' not found");
      return false;
    }
    NSError*       error   = nil;
    id<MTLLibrary> library = [res.device newLibraryWithURL:[NSURL fileURLWithPath:lib_path] error:&error];
    if (library == nil) {
      ocudulog::fetch_basic_logger("PHY").error("Metal equalizer: failed to load the shader library {}: {}",
                                                lib_path.UTF8String,
                                                error != nil ? error.localizedDescription.UTF8String : "nil error");
      return false;
    }
    id<MTLFunction> fn = [library newFunctionWithName:@"equalize_mxn"];
    if (fn == nil) {
      ocudulog::fetch_basic_logger("PHY").error("Metal equalizer: kernel 'equalize_mxn' not found");
      return false;
    }
    res.pipeline = [res.device newComputePipelineStateWithFunction:fn error:&error];
    // One dispatch for a whole group of symbols, same arithmetic (see equalize_mxn_batch).
    id<MTLFunction> fn_batch = [library newFunctionWithName:@"equalize_mxn_batch"];
    if (fn_batch == nil) {
      ocudulog::fetch_basic_logger("PHY").error("Metal equalizer: kernel 'equalize_mxn_batch' not found");
      return false;
    }
    res.pipeline_batch = [res.device newComputePipelineStateWithFunction:fn_batch error:&error];
    // Reads the received symbols off the device resource grid, so the equalizer's y input never
    // crosses the host (see gather_binding).
    id<MTLFunction> fn_gather = [library newFunctionWithName:@"gather_ch_re"];
    if (fn_gather == nil) {
      ocudulog::fetch_basic_logger("PHY").error("Metal equalizer: kernel 'gather_ch_re' not found");
      return false;
    }
    res.pipeline_gather = [res.device newComputePipelineStateWithFunction:fn_gather error:&error];
    // metal_kernel_fusion M1: the fused equalizer + demapper. Optional on purpose (see
    // pipeline_fused): a metallib that predates it keeps the two-stage route instead of failing the
    // whole equalizer, and supports_fused() is what tells the caller which of the two it got.
    //
    // Reported on stderr next to the gather provenance below, for the same reason: the .metallib is
    // loaded from the source tree at RUN time, so "does this build have the fused kernel" is not a
    // property of the binary and cannot be read from its commit stamp. A leg whose knob is set and
    // whose route is not taken because the library is stale is otherwise indistinguishable from a
    // knob that never reached the process.
    id<MTLFunction> fn_fused = [library newFunctionWithName:@"lane_grid_to_llr"];
    if (fn_fused != nil) {
      res.pipeline_fused = [res.device newComputePipelineStateWithFunction:fn_fused error:&error];
    }
    std::fprintf(stderr,
                 "[eq_impl] fused equalizer+demapper (lane_grid_to_llr): %s\n",
                 (res.pipeline_fused != nil)
                     ? "available"
                     : ((fn_fused == nil) ? "NOT IN THE LOADED METALLIB (the two-stage route only)"
                                          : "pipeline creation FAILED (the two-stage route only)"));
    // Batch 5e: the gather tables built where they are read. Optional like every other stage: a
    // metallib without it keeps the host-built tables (see eq_gather_tables).
    id<MTLFunction> fn_build_gather = [library newFunctionWithName:@"eq_build_gather"];
    if (fn_build_gather != nil) {
      res.pipeline_build_gather = [res.device newComputePipelineStateWithFunction:fn_build_gather
                                                                         options:MTLPipelineOptionNone
                                                                      reflection:nil
                                                                           error:&error];
    }
    // PROVENANCE, once per process: which builder the gather tables come from. The metallib is loaded
    // from the source tree at runtime, so the binary's commit stamp says nothing about it - and the
    // first question a leg that measures the write side raises is exactly this one.
    std::fprintf(stderr,
                 "[eq_impl] gather tables: %s\n",
                 (res.pipeline_build_gather != nil)
                     ? (eq_device_tables_enabled() ? "built on the device (eq_build_gather)"
                                                   : "built on the host, device builder OFF (OCUDU_EQ_DEV_TABLES=0)")
                     : "built on the host (no eq_build_gather in the metallib)");
    if (res.pipeline == nil) {
      ocudulog::fetch_basic_logger("PHY").error("Metal equalizer: pipeline creation failed: {}",
                                                error != nil ? error.localizedDescription.UTF8String : "nil error");
      return false;
    }
    ocudulog::fetch_basic_logger("PHY").debug("Metal equalizer: loaded pre-compiled shader library {}",
                                              lib_path.UTF8String);
  }
  return true;
}

bool equalizer_metal_engine::begin_batch()
{
  eq_engine_impl* engine = static_cast<eq_engine_impl*>(impl);
  if (engine == nullptr || eq_resources().pipeline == nil) {
    return false;
  }
  if (engine->batch_cb != nil) {
    return false; // a batch is already open
  }
  engine->batch_cb           = [eq_resources().queue commandBuffer];
  engine->batch_enc          = [engine->batch_cb computeCommandEncoder];
  engine->batch_n            = 0;
  [engine->batch_enc setComputePipelineState:eq_resources().pipeline];
  return engine->batch_enc != nil;
}

bool equalizer_metal_engine::enqueue(const ch_est_binding& h,
                                     const void* y,
                                     const void* sigma2,
                                     void*       eq,
                                     void*       nv,
                                     unsigned    nof_re,
                                     unsigned    nof_ports,
                                     unsigned    nof_layers,
                                     bool        mmse,
                                     float       noise_var,
                                     float       tx_scaling,
                                     float       h_scaling)
{
  eq_engine_impl* engine = static_cast<eq_engine_impl*>(impl);
  if (engine == nullptr || engine->batch_enc == nil) {
    return false;
  }
  // cbf16_t inputs: 4 bytes per complex sample, widened inside the kernel.
  const size_t h_bytes = ch_est_binding_bytes(h, nof_ports, nof_layers, nof_re);
  const size_t y_bytes = static_cast<size_t>(nof_ports) * nof_re * 4;
  const size_t s_bytes = static_cast<size_t>(nof_ports) * sizeof(float);
  const size_t eq_bytes = static_cast<size_t>(nof_layers) * nof_re * 2 * sizeof(float);
  const size_t nv_bytes = static_cast<size_t>(nof_layers) * nof_re * sizeof(float);
  // wrap_buffer() clears this flag when a no-copy wrap falls back to a copy. Reset it before the
  // wraps (not after, where it would overwrite the outcome) so the diagnostic reports the truth.
  engine->last_call_no_copy = true;
  wrapped_buffer b_h = wrap_buffer(engine, h.buffer, h_bytes);
  wrapped_buffer b_y = wrap_buffer(engine, y, y_bytes);
  wrapped_buffer b_s = wrap_buffer(engine, sigma2, s_bytes);
  wrapped_buffer b_eq = wrap_buffer(engine, eq, eq_bytes);
  wrapped_buffer b_nv = wrap_buffer(engine, nv, nv_bytes);
  if (b_h.buffer == nil || b_y.buffer == nil || b_s.buffer == nil || b_eq.buffer == nil || b_nv.buffer == nil) {
    return false;
  }
  const equalize_params_t params =
      make_params(h, nof_re, nof_ports, nof_layers, mmse, noise_var, tx_scaling, h_scaling);
  id<MTLComputeCommandEncoder> enc = engine->batch_enc;
  // The single-symbol kernel (equalize_mxn) reads its estimates at the offset h is bound at and never
  // touches the strides block: batch 5f removed the one-entry start table this path used to upload
  // (the kernel never read it - only the batched one did).
  // The single-symbol kernel reads everything it needs from `params`; the strides block is bound only
  // because the encoder carries the binding over (see setBytes in eq_encode_batch_dispatch), and its
  // values are the packed layout this path already uses.
  eq_strides_t single_strides{};
  single_strides.nof_symbols = 1;
  single_strides.eq_stride   = nof_re * nof_layers;
  single_strides.nv_stride   = nof_re * nof_layers;
  single_strides.h_starts[0] = h.offset;
  single_strides.y_starts[0] = 0; // the binding IS the symbol's region (relatives start at the binding)
  [enc setBytes:&single_strides length:sizeof(single_strides) atIndex:6];
  [enc setBuffer:b_h.buffer offset:b_h.offset atIndex:0];
  [enc setBuffer:b_y.buffer offset:b_y.offset atIndex:1];
  [enc setBuffer:b_eq.buffer offset:b_eq.offset atIndex:2];
  [enc setBuffer:b_nv.buffer offset:b_nv.offset atIndex:3];
  [enc setBuffer:b_s.buffer offset:b_s.offset atIndex:5];
  [enc setBytes:&params length:sizeof(params) atIndex:4];
  [enc dispatchThreads:MTLSizeMake(nof_re, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
  ++engine->batch_n;
  return true;
}

bool equalizer_metal_engine::batch_open() const
{
  const eq_engine_impl* engine = static_cast<const eq_engine_impl*>(impl);
  return (engine != nullptr) && (engine->batch_cb != nil);
}

/// One equalization the deferred path accumulated instead of encoding one dispatch per symbol.
struct eq_pending_t {
  equalizer_metal_engine::ch_est_binding h;
  /// True when \c h points into the buffer the channel estimator produced the estimates in, i.e.
  /// when its contents are written by a GPU dispatch that may still be in flight. Such a binding is
  /// never read on the host by the batched encoding: the dispatch reads it, exactly like the
  /// per-symbol path does (see eq_flush_hook).
  bool        h_on_device = false;
  /// Where the received symbols of this symbol come from. Valid means the resource grid holds them
  /// and the gather reads them there, so the caller did NOT stage them (see gather_binding).
  equalizer_metal_engine::gather_binding gather;
  const void* y         = nullptr;
  const void* sigma2    = nullptr;
  void*       eq        = nullptr;
  void*       nv        = nullptr;
  /// \brief LLR destination of this symbol when it was submitted through the FUSED route, else
  /// nullptr. Its soft bits per resource element come from \c mod, and the run's byte step between
  /// two consecutive destinations is what the kernel is told as \c llr_stride.
  void*       llrs      = nullptr;
  /// Modulation of a fused symbol, in the demapper engine's own numbering (MOD_QAM16 / MOD_QAM64 -
  /// the kernel branches on it). Zero on the two-stage route, which has no demapping to do.
  unsigned    mod       = 0;
  /// True when this symbol goes through the fused kernel: \c llrs and \c nv are then its outputs and
  /// \c eq stays null (metal_kernel_fusion M1 keeps the equalized symbol in registers). Kept as its
  /// own field rather than inferred from \c llrs so that a run can never mix the two encodings - they
  /// write different outputs from the same inputs.
  bool        fused     = false;
  unsigned    nof_re    = 0;
  unsigned    nof_ports = 0;
  unsigned    nof_layers = 0;
  bool        mmse      = false;
  float       noise_var = 0.0F;
  float       tx_scaling = 0.0F;
  float       h_scaling  = 0.0F;
};

/// Per-thread accumulation of the deferred burst (the burst itself is thread local), one list per
/// engine.
///
/// The equalizer submits one symbol per call, which used to encode one dispatch per symbol. The
/// dispatches are accumulated here instead and handed over through shared_burst's flush hook right
/// before the burst changes stage or commits, so a group of symbols whose geometry, noise path and
/// output strides match becomes ONE batched dispatch - without the caller having to collect
/// anything (the inputs are staged per symbol, exactly as before).
///
/// The lists are per engine because one thread can run several equalizers over its lifetime - the
/// concurrency test creates one per worker and switches between sequential demodulations - and a
/// list that survives its engine would be handed to the flush hook of the next one: the hook then
/// finds its own empty list, encodes nothing, and the group of the new engine never reaches the
/// GPU (the soft bits of every symbol but the first of the group stay zero).
struct eq_flush_state_t {
  std::unordered_map<void*, std::vector<eq_pending_t>> pending;
  /// Group staging handed over to a committed command buffer, recycled by the next flush (the
  /// kernels read it until that command buffer completes).
  std::vector<void*> inflight;
  /// Gather plan tables handed to a committed command buffer, kept alive the same way. They are
  /// Metal buffers, so they are owned (released) rather than freed.
  std::vector<id<MTLBuffer>> gather_tables;
  /// The hop's tables while the burst is being encoded (see eq_gather_tables): one build per hop,
  /// every dispatch of that hop reads them.
  gather_tables_t hop_tables;
  /// The plan they were built from, as an address. It must hold a POINTER: an unsigned truncated it
  /// on a 64-bit host and the key never matched the plan it was made from, so the cache never hit.
  ///
  /// \note This key is only valid WITHIN one hop (one flush): the demodulator allocates a fresh plan
  ///       object per hop, and the allocator hands the same address back for it, so an address match
  ///       across hops means "a different plan that happens to live where the old one lived". The
  ///       cache is invalidated when the flush is recycled (see eq_flush_recycle).
  uintptr_t hop_tables_plan  = 0;
  bool      hop_tables_valid = false;
  /// \brief dev doc 6.45: the same once-per-hop rule for the DEVICE-built tables.
  ///
  /// WHY IT EXISTS. The cache above was written for the HOST path, and `eq_gather_tables()` tries the
  /// device path FIRST and returns as soon as it succeeds - so with the device tables (the default since
  /// batch 5e) the table was rebuilt on EVERY call, i.e. once per RUN of symbols, and a hop has ~3 runs
  /// because the run predicate breaks on `estimates`. Measured on air (leg `p30-n78-dispatch2`, 147,075
  /// hops): `sites(ch_gather=441246 ...)` = 3.0 builds per hop against the documented "one build per hop,
  /// every dispatch of that hop reads them" (see hop_tables above), and the hop's fused command buffer
  /// carried 12.0 dispatches (9.0 of them the equalizer's: 3 runs x [build, gather y, equalize]).
  /// One build per hop is what the device path always intended; this is that cache, not a new mechanism.
  uintptr_t dev_tables_plan  = 0;
  bool      dev_tables_valid = false;
};
static eq_flush_state_t& eq_flush_state()
{
  static thread_local eq_flush_state_t s;
  return s;
}

/// Accumulated dispatches of \p engine in this thread.
static std::vector<eq_pending_t>& eq_pending(void* engine)
{
  return eq_flush_state().pending[engine];
}

namespace {
void eq_pending_release(void* engine)
{
  // The work this engine accumulated must not outlive it: the entries point at the caller's input
  // buffers, and their addresses are reusable, so a later engine that happens to be allocated at
  // the same address would inherit them and encode a group of dangling dispatches. Handing it over
  // keeps the burst's dispatches; dropping it would leave the caller's outputs at their old values.
  metal::shared_burst::flush_pending();
  eq_pending(engine).clear();
  if (metal::shared_burst::flush_hook_context() == engine) {
    metal::shared_burst::set_flush_hook(nullptr, nullptr);
  }
}
/// Recycles the group staging of the previous flush (its command buffer was waited for).
/// \brief The device-built gather tables against the host's (OCUDU_EQ_TABLE_CHECK, batch 5e).
///
/// The device builder is a SECOND implementation of the mapping in
/// channel_equalizer_device_grid.cpp, and the rule this port follows for duplicated mappings (the
/// twiddle tables, the DFT butterflies) is that something has to compare them - otherwise "the device
/// builds the same tables" is a claim, not a fact. This expands the host's blob for each geometry the
/// engine built on the device and compares the two element for element, reporting the first
/// differences and a summary line.
///
/// \note It reads the device tables at DESTRUCTION, i.e. after the harness has waited for the work:
///       the dispatches of one hop accumulate in one command buffer, so a comparison made between two
///       of its flushes reads tables the GPU has not written yet (measured: it reports every entry as
///       zero, which is the probe's timing and not the kernel's output).
struct eq_dbg_pending_t {
  ch_gather_desc::geometry_t geo{};
  std::vector<uint8_t>       blob;
};
static std::vector<eq_dbg_pending_t> g_dbg_queue;
static eq_engine_impl*               g_dbg_engine = nullptr;
void eq_dbg_dump_tables();

static void eq_flush_recycle()
{
  eq_dbg_dump_tables();
  eq_flush_state_t& st = eq_flush_state();
  for (void* p : st.inflight) {
    compat::aligned_free(p);
  }
  st.inflight.clear();
  st.gather_tables.clear();
  // The cached gather tables die with the hop that built them: they are read by command buffers this
  // flush has already handed over, and their identity key (the plan's address) is REUSABLE - the
  // demodulator builds a new plan object per hop, and the allocator hands back the same address for
  // it. Keeping the cache across hops therefore served the previous hop's tables to the new hop,
  // which is worse than a missing cache: the entries name the wrong resource elements.
  st.hop_tables_valid = false;
  st.dev_tables_valid = false; // dev doc 6.45: the device tables follow the same hop lifetime
}

/// Encodes every accumulated symbol into the open burst: one batched dispatch per run of symbols
/// that share geometry, noise path, scaling and output strides, and the per-symbol kernel for the
/// runs that do not. Returns the pipeline the dispatches were encoded with.
/// \brief Encodes one batched group dispatch onto \p enc and returns the pipeline it used.
///
/// Both routes into the batched kernel go through this: the deferred flush (which owns the run's
/// staging and the estimator's device slice) and the explicit enqueue_burst_batch_at() entry (which
/// is handed the caller's arrays). The binding sequence lives here exactly once - two copies is
/// what let the deferred route drift away from the entry the probe validates.
/// \param h_base_bytes Byte offset of the run's first estimate inside \p b_h.
static id<MTLComputePipelineState> eq_encode_batch_dispatch(id<MTLComputeCommandEncoder> enc,
                                                           const wrapped_buffer&         b_h,
                                                           const wrapped_buffer&         b_y,
                                                           const wrapped_buffer&         b_eq,
                                                           const wrapped_buffer&         b_nv,
                                                           const wrapped_buffer&         b_s,
                                                           const equalize_params_t&      params,
                                                           const eq_strides_t&           strides,
                                                           size_t                        h_base_bytes,
                                                           unsigned                      nof_re,
                                                           unsigned                      n_run)
{
  if ((enc == nil) || (b_h.buffer == nil) || (b_y.buffer == nil) || (b_eq.buffer == nil) ||
      (b_nv.buffer == nil) || (b_s.buffer == nil)) {
    return nil;
  }
  id<MTLComputePipelineState> pipeline = (n_run > 1) ? eq_resources().pipeline_batch : eq_resources().pipeline;
  [enc setComputePipelineState:pipeline];
  [enc setBuffer:b_h.buffer offset:(b_h.offset + h_base_bytes) atIndex:0];
  [enc setBuffer:b_y.buffer offset:b_y.offset atIndex:1];
  [enc setBuffer:b_eq.buffer offset:b_eq.offset atIndex:2];
  [enc setBuffer:b_nv.buffer offset:b_nv.offset atIndex:3];
  [enc setBytes:&params length:sizeof(params) atIndex:4];
  [enc setBuffer:b_s.buffer offset:b_s.offset atIndex:5];
  // The per-symbol starts travel in the strides block for BOTH kernels (batch 5f): the single-symbol
  // one reads h_starts[0], which is the offset it was bound at, i.e. a plain zero step.
  [enc setBytes:&strides length:sizeof(strides) atIndex:6];
  [enc dispatchThreads:MTLSizeMake(nof_re, n_run, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
  metal::shared_burst::count_dispatch(metal::shared_burst::stage::equalizer);
    eq_site_diag().y_batch.fetch_add(1, std::memory_order_relaxed);
  return pipeline;
}

/// \brief Soft bits one resource element produces, i.e. the modulation order of a fused symbol.
///
/// The fused kernel implements QPSK, 16QAM and 64QAM (see ocudu_lane_fused.metal), and the three
/// differ in exactly this: how many bytes of the caller's LLR slot one resource element fills. Named
/// in ONE place so the run-bound check in the flush hook, the span the encoder maps and the kernel's
/// own branch cannot drift apart. The ids are the DEMAPPER ENGINE's (see mod_id_of()).
static unsigned llr_bytes_per_re(unsigned mod)
{
  switch (mod) {
    case 0u:
      return 2u; // MOD_QPSK
    case 2u:
      return 6u; // MOD_QAM64
    default:
      return 4u; // MOD_QAM16
  }
}

/// \brief Encodes the FUSED dispatch (metal_kernel_fusion M1): the same run, the same grid and the
/// same per-symbol tables as the batch encoder above, with the LLRs in place of the equalized symbols.
///
/// The binding order is the one ocudu_lane_fused.metal declares: b0 h, b1 y, b2 sigma2, b3 llrs,
/// b4 the equalizer's params, b5 its per-symbol strides, b6 the LLR byte step, b7 the post-equalization
/// noise variances. \c eq is not bound at all - the kernel computes the equalized symbol in registers
/// and only its soft bits and its noise variance leave - so this encoder cannot be reached by accident
/// from the two-stage route.
///
/// \param llr_stride Bytes between two OFDM symbols of \p b_llrs (0 for a single-symbol run).
static id<MTLComputePipelineState> eq_encode_fused_dispatch(id<MTLComputeCommandEncoder> enc,
                                                           const wrapped_buffer&         b_h,
                                                           const wrapped_buffer&         b_y,
                                                           const wrapped_buffer&         b_s,
                                                           const wrapped_buffer&         b_llrs,
                                                           const wrapped_buffer&         b_nv,
                                                           const equalize_params_t&      params,
                                                           const eq_strides_t&           strides,
                                                           uint32_t                      llr_stride,
                                                           uint32_t                      mod,
                                                           unsigned                      nof_re,
                                                           unsigned                      n_run)
{
  if ((enc == nil) || (b_h.buffer == nil) || (b_y.buffer == nil) || (b_s.buffer == nil) ||
      (b_llrs.buffer == nil) || (b_nv.buffer == nil)) {
    return nil;
  }
  // The fused kernel is its own pipeline: it must not be bound through eq_resources().pipeline(_batch),
  // whose signature takes eq/nv at indices 2 and 3.
  id<MTLComputePipelineState> pipeline = eq_resources().pipeline_fused;
  if (pipeline == nil) {
    return nil;
  }
  [enc setComputePipelineState:pipeline];
  [enc setBuffer:b_h.buffer offset:b_h.offset atIndex:0];
  [enc setBuffer:b_y.buffer offset:b_y.offset atIndex:1];
  [enc setBuffer:b_s.buffer offset:b_s.offset atIndex:2];
  [enc setBuffer:b_llrs.buffer offset:b_llrs.offset atIndex:3];
  [enc setBytes:&params length:sizeof(params) atIndex:4];
  [enc setBytes:&strides length:sizeof(strides) atIndex:5];
  [enc setBytes:&llr_stride length:sizeof(llr_stride) atIndex:6];
  [enc setBuffer:b_nv.buffer offset:b_nv.offset atIndex:7];
  [enc setBytes:&mod length:sizeof(mod) atIndex:8];
  [enc dispatchThreads:MTLSizeMake(nof_re, n_run, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
  // The dispatch carries BOTH stages' work, and it is counted as the equalizer's because that is the
  // engine that encodes it here. What the probe's split is read for - how many dispatches a hop takes -
  // is unaffected: the fused hop simply has one fewer.
  metal::shared_burst::count_dispatch(metal::shared_burst::stage::equalizer);
  return pipeline;
}

/// \brief Builds the tap and entry tables of a whole hop.
///
/// The tables describe the hop's ALLOCATION, not the symbols one dispatch happens to carry: the
/// entries of a symbol and their positions in the table do not depend on which symbols travel
/// together. So one table serves every dispatch of the hop - the kernel enters it at the run's first
/// symbol (see gather_params::first_symbol) - and it is built once per hop, not once per dispatch.
/// That matters: a rebuild costs a copy of the entry table (tens of KB for a wide allocation) plus
/// two Metal buffer allocations, and the pipeline reaches four dispatches per slot.
///
/// \param[in] plan The hop's plan, owned by the caller.
/// \return The tables, or an empty blob when the plan describes no symbols.
static gather_tables_t eq_build_gather_tables(const ch_gather_desc& plan)
{
  gather_tables_t blob;
  if (!plan.is_valid()) {
    return blob;
  }
  // One tap per symbol of the hop: the run's symbols are a window into it, so the table does not
  // depend on the window and stays valid for every dispatch of the hop.
  const size_t taps_bytes    = static_cast<size_t>(plan.nof_symbols) * sizeof(gather_tap_t);
  const size_t entries_bytes = plan.size() * sizeof(gather_entry_t);
  blob.resize(taps_bytes + entries_bytes);
  auto* taps    = reinterpret_cast<gather_tap_t*>(blob.data());
  auto* entries = reinterpret_cast<gather_entry_t*>(blob.data() + taps_bytes);

  for (unsigned k = 0; k != plan.nof_symbols; ++k) {
    const ch_gather_symbol& run = plan.symbols[k];
    taps[k] = gather_tap_t{run.symbol, run.entry_base, run.nof_entries};
  }
  for (unsigned k = 0; k != plan.size(); ++k) {
    entries[k] = gather_entry_t{plan.entries[k].subc, plan.entries[k].dest};
  }
  return blob;
}

/// \brief One gather table as its own Metal buffer.
///
/// The taps and the entries live in one host allocation, but each is bound to its own MTLBuffer:
/// slicing a shared buffer with setBuffer:offset: is what a dispatch read its neighbour's slice
/// through once already (see eq_make_h_starts), and a mis-resolved offset here makes the kernel
/// read a plan that is not the one it was handed.
static id<MTLBuffer> eq_make_gather_table(const void* data, size_t bytes)
{
  if ((data == nullptr) || (bytes == 0)) {
    return nil;
  }
  // Batch 0: the tables "describe the allocation" and do not depend on which symbols a dispatch
  // carries, so the same bytes come back hop after hop for a given plan. Cached instead of rebuilt.
  return eq_cached_table(metal::shared_queue::device(), data, bytes);
}

/// \brief Builds the two gather tables on the DEVICE, once per geometry change (batch 5e).
///
/// The host used to expand the plan and upload the result: 6 uploads and 26612 bytes for a 25 PRB hop,
/// on the ~4% of hops whose allocation changed - 3.38 MB over an air leg, and the last host write the
/// fused lane made apart from a 56-byte table (design doc 19). The expansion is pure geometry, so it
/// moves to a kernel that reads the same parameters the rest of the chain does.
///
/// The dispatch is encoded ONLY when the geometry changed: the tables live in device memory across
/// hops, so an unchanged geometry reuses them, and the cost of the change is a small dispatch instead
/// of a 26 KB copy.
///
/// \param[in] engine   The engine whose device buffers hold the tables.
/// \param[in] enc      The encoder whose gather will read them (same command buffer: the kernel writes
///                     the very buffers the gather binds, and Metal orders that hazard itself).
/// \param[in] plan     The hop's plan.
/// \return True when the device buffers hold this plan's tables (built now or already).
static bool eq_build_gather_on_device(eq_engine_impl* engine, id<MTLComputeCommandEncoder> enc, const ch_gather_desc& plan)
{
  {
    static bool once = false;
    if (!once) {
      once = true;
      std::fprintf(stderr, "[eq_dbg] build called: enc=%d pipe=%d valid=%d dmrs=%#x syms=%u devknob=%d\n",
                   enc != nil ? 1 : 0, eq_resources().pipeline_build_gather != nil ? 1 : 0,
                   plan.is_valid() ? 1 : 0, plan.geometry.dmrs_sym_bits, plan.nof_symbols,
                   eq_device_tables_enabled() ? 1 : 0);
    }
  }
  eq_device_tables_t& t = engine->dev_tables;
  // From here on, a `false` return means "the device buffers do NOT hold this geometry": the caller
  // falls back to the host tables, and eq_gather_taps()/eq_gather_entries() must agree with that -
  // returning a stale geometry's buffers to a gather whose tables were just uploaded would be exactly
  // the silent wrong-RE defect the content cache exists to prevent.
  t.valid = false;
  if ((enc == nil) || (eq_resources().pipeline_build_gather == nil) || !plan.is_valid() ||
      plan.geometry.dmrs_sym_bits == 0) {
    return false;
  }
  if (t.valid && (t.geometry == plan.geometry) && (t.taps_buf != nil) && (t.entries_buf != nil)) {
    return true; // the buffers already hold exactly this geometry
  }
  // The buffers, allocated once for the MAXIMUM a plan can need (see eq_device_tables_t).
  if ((t.taps_mem == nullptr) || (t.entries_mem == nullptr)) {
    const size_t page       = compat::page_size();
    const size_t taps_bytes = ((static_cast<size_t>(ch_gather_max_symbols) * sizeof(gather_tap_t) + page - 1) / page) * page;
    const size_t ent_bytes  = ((static_cast<size_t>(ch_gather_max_entries) * sizeof(gather_entry_t) + page - 1) / page) * page;
    t.taps_mem              = compat::aligned_alloc(page, taps_bytes);
    t.entries_mem           = compat::aligned_alloc(page, ent_bytes);
    if ((t.taps_mem == nullptr) || (t.entries_mem == nullptr)) {
      compat::aligned_free(t.taps_mem);
      compat::aligned_free(t.entries_mem);
      t.taps_mem    = nullptr;
      t.entries_mem = nullptr;
      return false;
    }
    t.taps_buf    = metal::shared_queue::wrap_no_copy(eq_resources().device, t.taps_mem, taps_bytes);
    t.entries_buf = metal::shared_queue::wrap_no_copy(eq_resources().device, t.entries_mem, ent_bytes);
    if ((t.taps_buf == nil) || (t.entries_buf == nil)) {
      return false;
    }
  }
  if ((t.taps_buf == nil) || (t.entries_buf == nil)) {
    return false;
  }

  struct eq_gather_build_params {
    uint64_t rb_words[ch_gather_max_rb_words];
    uint32_t first_symbol;
    uint32_t nof_symbols;
    uint32_t dmrs_sym_bits;
    uint32_t active_re;
    uint32_t active_re_dmrs;
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
  };
  static_assert(sizeof(eq_gather_build_params) == 72, "eq_gather_build_params must match the MSL declaration");
  eq_gather_build_params p{};
  for (unsigned w = 0; w != ch_gather_max_rb_words; ++w) {
    p.rb_words[w] = plan.geometry.rb_words[w];
  }
  p.first_symbol       = plan.geometry.first_symbol;
  p.nof_symbols        = plan.nof_symbols;
  p.dmrs_sym_bits      = plan.geometry.dmrs_sym_bits;
  p.active_re          = plan.geometry.active_re_per_prb;
  p.active_re_dmrs     = plan.geometry.active_re_per_prb_dmrs;

  [enc setComputePipelineState:eq_resources().pipeline_build_gather];
  [enc setBuffer:t.taps_buf offset:0 atIndex:0];
  [enc setBuffer:t.entries_buf offset:0 atIndex:1];
  [enc setBytes:&p length:sizeof(p) atIndex:2];
  // One thread per (common resource block, symbol of the hop), clamped inside the kernel to the mask's
  // width and the slot's symbols: an unallocated PRB returns immediately, so the grid is the mask's
  // own width and the cost of a narrow hop is threads that do nothing.
  [enc dispatchThreads:MTLSizeMake(275, std::max(plan.nof_symbols, 1u), 1)
      threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  metal::shared_burst::count_dispatch(metal::shared_burst::stage::equalizer);
    eq_site_diag().ch_gather.fetch_add(1, std::memory_order_relaxed);
  t.geometry = plan.geometry;
  t.valid    = true;
  if (std::getenv("OCUDU_EQ_TABLE_CHECK") != nullptr) {
    // Keep the HOST blob for the same geometry, to be compared against what the kernel wrote once the
    // command buffer that carries it has completed (see eq_dbg_dump_tables()).
    eq_dbg_pending_t entry;
    entry.geo  = plan.geometry;
    entry.blob = eq_build_gather_tables(plan);
    g_dbg_queue.push_back(std::move(entry));
    g_dbg_engine = engine;
  }
  return true;
}

/// See eq_dbg_dump_tables() above: the device-built tables against the host's, byte for byte, once the
/// command buffer that built them has completed.
void eq_dbg_dump_tables()
{
  if (g_dbg_queue.empty() || (g_dbg_engine == nullptr)) {
    return;
  }
  // Only ever called once the work has completed - from the engine destructor, after the harness waited
  // - and NOT between two builds of the same hop: the dispatches of one hop accumulate in ONE command
  // buffer (the burst), so a comparison made between two of its flushes reads tables the GPU has not
  // written yet and reports a mismatch that is the probe's own timing.
  const eq_dbg_pending_t    pending = g_dbg_queue.front();
  g_dbg_queue.erase(g_dbg_queue.begin());
  const ch_gather_desc::geometry_t& g_dbg_geo = pending.geo;
  const std::vector<uint8_t>&       g_dbg_host_blob = pending.blob;
  const eq_device_tables_t& t = g_dbg_engine->dev_tables;
  if ((t.taps_mem == nullptr) || (t.entries_mem == nullptr)) {
    return;
  }
  const auto* taps    = static_cast<const gather_tap_t*>(t.taps_mem);
  const auto* entries = static_cast<const gather_entry_t*>(t.entries_mem);
  const auto* h_taps  = reinterpret_cast<const gather_tap_t*>(g_dbg_host_blob.data());
  const auto* h_ent   = reinterpret_cast<const gather_entry_t*>(g_dbg_host_blob.data() +
                                                            14u * sizeof(gather_tap_t));
  const unsigned nof_sym = 14;
  unsigned bad_tap = 0;
  unsigned bad_ent = 0;
  unsigned first_bad_ent = 0;
  unsigned nof_ent = 0;
  for (unsigned k = 0; k != nof_sym; ++k) {
    if ((taps[k].symbol != h_taps[k].symbol) || (taps[k].offset != h_taps[k].offset) ||
        (taps[k].nof_re != h_taps[k].nof_re)) {
      if (bad_tap < 4) {
        std::fprintf(stderr,
                     "[eq_tables] tap %u: device {sym=%u off=%u n=%u} host {sym=%u off=%u n=%u}\n",
                     k, taps[k].symbol, taps[k].offset, taps[k].nof_re,
                     h_taps[k].symbol, h_taps[k].offset, h_taps[k].nof_re);
      }
      ++bad_tap;
    }
    nof_ent += h_taps[k].nof_re;
  }
  for (unsigned i = 0; i != nof_ent; ++i) {
    if ((entries[i].subc != h_ent[i].subc) || (entries[i].dest != h_ent[i].dest)) {
      if (bad_ent < 4) {
        std::fprintf(stderr, "[eq_tables] entry %u: device {subc=%u dest=%u} host {subc=%u dest=%u}\n",
                     i, entries[i].subc, entries[i].dest, h_ent[i].subc, h_ent[i].dest);
      }
      if (bad_ent == 0) {
        first_bad_ent = i;
      }
      ++bad_ent;
    }
  }
  std::fprintf(stderr,
               "[eq_tables] geometry first_sym=%u dmrs=%#x active=%#x active_dmrs=%#x words=%llx/%llx | "
               "taps bad=%u  entries bad=%u of %u (first at %u)\n",
               g_dbg_geo.first_symbol, g_dbg_geo.dmrs_sym_bits, g_dbg_geo.active_re_per_prb,
               g_dbg_geo.active_re_per_prb_dmrs,
               static_cast<unsigned long long>(g_dbg_geo.rb_words[0]),
               static_cast<unsigned long long>(g_dbg_geo.rb_words[1]),
               bad_tap, bad_ent, nof_ent, first_bad_ent);
}

/// \brief The hop's gather tables as Metal buffers, built once and reused by every dispatch of the
/// hop (see eq_build_gather_tables).
///
/// The tables a gather dispatch reads do NOT depend on which symbols the dispatch carries: they
/// describe the allocation, and the kernel enters them at the run's first symbol. So they are built
/// and uploaded once per hop and shared by the (up to four) dispatches of that hop - rebuilding
/// them per dispatch is a copy of the entry table plus two Metal buffer allocations EACH, which is
/// what made the device gather cost more on the host than the memcpy it replaces.
///
/// Batch 5e: by DEFAULT the tables are built by the eq_build_gather KERNEL into this engine's own
/// buffers, and only a geometry change costs anything (see eq_build_gather_on_device). The host path
/// below stays for the A/B (OCUDU_EQ_DEV_TABLES=0) and for a metallib without the kernel.
///
/// \param[in] engine The engine (its device tables are one of the two destinations).
/// \param[in] enc    The encoder the gather will be encoded into, or nil when there is none yet.
/// \param[in] plan   The hop's plan.
/// \return False when the tables could not be built or uploaded.
static bool eq_gather_tables(eq_engine_impl* engine, id<MTLComputeCommandEncoder> enc, const ch_gather_desc& plan)
{
  eq_flush_state_t& st = eq_flush_state();
  if (eq_device_tables_enabled()) {
    // ONE build per hop (dev doc 6.45): the kernel writes tables every dispatch of this hop reads, so a
    // rebuild per RUN is repeated work - and it is encoded as a dispatch of its own each time, which is
    // what the air leg counted. The key is the plan's ADDRESS and it is only valid within a hop, exactly
    // like the host cache below (see hop_tables_plan, and eq_flush_recycle() for the invalidation).
    if (st.dev_tables_valid && (st.dev_tables_plan == reinterpret_cast<uintptr_t>(&plan))) {
      return true;
    }
    if (eq_build_gather_on_device(engine, enc, plan)) {
      st.dev_tables_plan  = reinterpret_cast<uintptr_t>(&plan);
      st.dev_tables_valid = true;
      return true;
    }
  }
  if (st.hop_tables_valid && (st.hop_tables_plan == reinterpret_cast<uintptr_t>(&plan))) {
    return true;
  }
  st.hop_tables       = eq_build_gather_tables(plan);
  st.hop_tables_plan  = reinterpret_cast<uintptr_t>(&plan);
  st.hop_tables_valid = !st.hop_tables.empty();
  if (!st.hop_tables_valid) {
    return false;
  }
  // The buffers are handed to a command buffer, so they are kept until it completed - the same rule
  // the staging follows (see eq_flush_recycle).
  const size_t taps_bytes = static_cast<size_t>(plan.nof_symbols) * sizeof(gather_tap_t);
  id<MTLBuffer> b_taps    = eq_make_gather_table(st.hop_tables.data(), taps_bytes);
  id<MTLBuffer> b_entries = eq_make_gather_table(st.hop_tables.data() + taps_bytes, st.hop_tables.size() - taps_bytes);
  if ((b_taps == nil) || (b_entries == nil)) {
    st.hop_tables_valid = false;
    return false;
  }
  st.gather_tables.push_back(b_taps);
  st.gather_tables.push_back(b_entries);
  return true;
}

/// The hop's tap buffer: the engine's device table when the device built it, the uploaded one
/// otherwise.
static id<MTLBuffer> eq_gather_taps(eq_engine_impl* engine)
{
  if ((engine != nullptr) && engine->dev_tables.valid && (engine->dev_tables.taps_buf != nil)) {
    return engine->dev_tables.taps_buf;
  }
  const eq_flush_state_t& st = eq_flush_state();
  return (st.gather_tables.size() >= 2) ? st.gather_tables[st.gather_tables.size() - 2] : nil;
}

/// The hop's entry table buffer, from the same two places (see eq_gather_taps).
static id<MTLBuffer> eq_gather_entries(eq_engine_impl* engine)
{
  if ((engine != nullptr) && engine->dev_tables.valid && (engine->dev_tables.entries_buf != nil)) {
    return engine->dev_tables.entries_buf;
  }
  const eq_flush_state_t& st = eq_flush_state();
  return st.gather_tables.empty() ? nil : st.gather_tables.back();
}

/// \brief Whether a run of received symbols may be read WHERE THE GRID WROTE THEM (dev doc 6.47).
///
/// The gather exists because the resource elements the equalizer consumes are, in general, not a
/// contiguous run of the grid: the DM-RS comb and the gaps between allocated PRBs leave holes, so
/// the elements have to be PACKED into the equalizer's [symbol][port][re] staging. That is a pure
/// transport (the plan's own header says so: "every element is a cbf16_t copied bit for bit, never
/// converted"), so when the elements of a whole run happen to be the grid's own consecutive
/// subcarriers, the packed staging is the grid - and a dispatch that copies bytes onto themselves is
/// pure launch latency, which is what the hop's window is made of (dev doc 6.44: 12 dispatches in a
/// 613 us window against ~150 us of arithmetic).
///
/// The equalization kernel addresses its y input as "one buffer, one offset, a per-symbol stride"
/// (see eq_encode_batch_dispatch), so a directly bound run needs exactly three things:
///   * ONE receive port - the kernel steps by p.nof_re within a symbol, and the grid steps by its
///     own port stride;
///   * every symbol of the run holding the grid's consecutive subcarriers c0, c0 + 1, ... (the
///     plan's per-symbol \c dense flag, which a DM-RS comb or a PRB gap clears);
///   * the symbols of the run being consecutive grid symbols, which they are by construction.
/// Then y is the grid at (c0, first symbol), stepped by the grid's own symbol stride - the very
/// elements, in the very order, the gather would have copied.
///
/// \note The dispatch the change removes is NOT a command buffer: both the gather and the
///       equalization were already dispatches of the hop's one fused command buffer, so the number
///       of buffers in flight (V4, `cbs/lane`) is untouched by construction (dev doc 6.44 (4)).
///
/// Escape hatch: OCUDU_EQ_DIRECT_GRID=0 restores the gather for every run, which is the A/B arm and
/// the counterexample reading of a leg whose direct count is zero.
static bool eq_direct_grid_enabled()
{
  static const bool enabled = []() {
    const char* env = std::getenv("OCUDU_EQ_DIRECT_GRID");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  return enabled;
}

/// \brief Whether ONE symbol of a gathered run can be read where the grid wrote it (dev doc 6.58).
///
/// It is the per-symbol half of eq_direct_grid_run(), and it exists for the RUN PREDICATE: a run whose
/// symbols are not consecutive in the grid - a hop whose DM-RS symbols carry no data never submits them, so
/// the symbols the run carries skip those rows - can only be expressed on the DIRECT path, because the
/// gather enters its tap table at the run's first symbol and walks it symbol by symbol. The extension may
/// therefore cross such a hole only while every symbol of the run stays readable in place.
///
/// \note It records NO miss reason on purpose: the histogram belongs to the per-run decision (the run-level
///       predicate owns it), and counting here would report a knob that is off once per symbol of a hop.
static bool eq_symbol_direct_readable(const ch_gather_desc& plan,
                                      unsigned              plan_index,
                                      unsigned              nof_re,
                                      unsigned              subc_base)
{
  if (!eq_direct_grid_enabled() || (plan.grid.subc_stride != 1) || (plan_index >= plan.nof_symbols)) {
    return false;
  }
  const ch_gather_symbol& sym = plan.symbols[plan_index];
  return sym.dense && (sym.nof_entries == nof_re) && (sym.subc_base == subc_base) &&
         (static_cast<size_t>(subc_base) + nof_re <= plan.grid.nof_subc) &&
         (static_cast<size_t>(sym.symbol) < plan.grid.nof_symb);
}

/// \brief Whether the run whose plan indices are \p run_plan_index can be read in the grid itself.
///
/// \param[in]  run_plan_index Plan index of each symbol of the RUN, in run order. It is NOT
///             <tt>first_symbol + k</tt>: a run may cross a hole (dev doc 6.58 - a DM-RS symbol a hop never
///             submits is a grid symbol no run carries), so the run's symbols are the plan entries its own
///             pending symbols name. Asking the plan about consecutive indices instead of these is a defect
///             that has already been made twice in this file (the run predicate and this predicate): both
///             times the answer came back about a DM-RS symbol, which is not dense and holds no resource
///             elements, and both times the whole hop stayed split into runs.
/// \param[out] subc_base Grid subcarrier the run's symbols start at, when the answer is true.
/// \return True when the equalization can read the grid in place (no gather, no y staging).
static bool eq_direct_grid_run(const ch_gather_desc& plan,
                               const unsigned*       run_plan_index,
                               unsigned              n_run,
                               unsigned              nof_ports,
                               unsigned              nof_re,
                               unsigned&             subc_base)
{
  subc_base = 0;
  if (!eq_direct_grid_enabled()) {
    eq_direct_note_miss(eq_direct_miss::disabled);
    return false;
  }
  // One port: y within a symbol is [port][re] with a port stride of nof_re, which the grid's port
  // stride (a whole plane of symbols) is not.
  if (nof_ports != 1) {
    eq_direct_note_miss(eq_direct_miss::ports);
    return false;
  }
  if (plan.grid.subc_stride != 1) {
    eq_direct_note_miss(eq_direct_miss::stride);
    return false;
  }
  if ((n_run == 0) || (run_plan_index[0] >= plan.nof_symbols)) {
    eq_direct_note_miss(eq_direct_miss::len);
    return false;
  }
  const ch_gather_symbol& head = plan.symbols[run_plan_index[0]];
  for (unsigned k = 0; k != n_run; ++k) {
    if (run_plan_index[k] >= plan.nof_symbols) {
      eq_direct_note_miss(eq_direct_miss::len);
      return false;
    }
    const ch_gather_symbol& sym = plan.symbols[run_plan_index[k]];
    // The kernel reads exactly nof_re elements per symbol of the run: a symbol holding a different
    // number of resource elements would make it read its neighbour's row.
    if (sym.nof_entries != nof_re) {
      eq_direct_note_miss(eq_direct_miss::len);
      return false;
    }
    if (!sym.dense) {
      eq_direct_note_miss(eq_direct_miss::holes);
      return false;
    }
    // One base for the whole run: every symbol of the run reads the grid's subcarriers subc_base, subc_base+1,
    // ... of ITS OWN row. The rows need NOT be adjacent any more (dev doc 6.58): the batch kernel addresses y
    // through the run's per-symbol y_starts table, so a run that skips the DM-RS symbols a hop never submits
    // reads each data symbol where it really is. Before that table existed this clause demanded consecutive
    // rows, and the whole hop could not be one dispatch.
    if ((k != 0) && (sym.subc_base != head.subc_base)) {
      eq_direct_note_miss(eq_direct_miss::start);
      return false;
    }
    if ((static_cast<size_t>(sym.symbol) >= plan.grid.nof_symb) ||
        (static_cast<size_t>(sym.subc_base) + nof_re > plan.grid.nof_subc)) {
      eq_direct_note_miss(eq_direct_miss::bounds);
      return false;
    }
  }
  subc_base = head.subc_base;
  return true;
}

/// \brief Dispatches the gather of the run's received symbols off the device grid.
///
/// One thread per (resource element, OFDM symbol of the run). The device work is a plain copy, and
/// it is encoded in the same command buffer right before the equalization that consumes it: the
/// equalization reads y afterwards, so the barrier the burst inserts between pipelines orders the
/// two (the gather is its own pipeline, so the change is one).
/// \return False when the dispatch could not be encoded; the caller then keeps the host-gathered y.
static bool eq_encode_gather_dispatch(id<MTLComputeCommandEncoder> enc,
                                      const wrapped_buffer&          b_grid,
                                      const wrapped_buffer&          b_y,
                                      const ch_gather_desc&          plan,
                                      unsigned                       first_symbol,
                                      unsigned                       n_sym,
                                      unsigned                       nof_ports,
                                      unsigned                       nof_re,
                                      id<MTLBuffer>                  b_taps,
                                      id<MTLBuffer>                  b_entries)
{
  // The tables are whichever pair the caller resolved (the device's own, batch 5e's default, or the
  // host's upload): what this dispatch needs is that BOTH buffers exist. It used to also require the
  // host blob to be non-empty, which was a proxy for "a table was built" while the host was the only
  // builder - and it silently disabled the gather once the device built them, so the equalization ran
  // on a y staging nothing had filled (measured: every gathered run silently lost its dispatch, and
  // the soft bits moved by ~3%).
  if ((enc == nil) || (b_grid.buffer == nil) || (b_y.buffer == nil) || (b_taps == nil) ||
      (b_entries == nil) || (n_sym == 0)) {
    return false;
  }
  const gather_params_t p{b_grid.offset,
                          n_sym,
                          nof_ports,
                          nof_re,
                          plan.grid.subc_stride,
                          plan.grid.symb_stride,
                          plan.grid.port_stride,
                          first_symbol};
  [enc setComputePipelineState:eq_resources().pipeline_gather];
  [enc setBuffer:b_grid.buffer offset:0 atIndex:0];
  [enc setBuffer:b_y.buffer offset:b_y.offset atIndex:1];
  [enc setBytes:&p length:sizeof(p) atIndex:2];
  [enc setBuffer:b_entries offset:0 atIndex:3];
  [enc setBuffer:b_taps offset:0 atIndex:4];
  [enc dispatchThreads:MTLSizeMake(nof_re, n_sym, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
  metal::shared_burst::count_dispatch(metal::shared_burst::stage::equalizer);
    eq_site_diag().y_gather.fetch_add(1, std::memory_order_relaxed);
  return true;
}

static id<MTLComputePipelineState> eq_flush_hook(void* context, id<MTLComputeCommandEncoder> enc)
{
  eq_engine_impl* engine = static_cast<eq_engine_impl*>(context);
  if ((enc == nil) || (engine == nullptr)) {
    return nil;
  }
  // This engine's pending list in this thread (see eq_flush_state_t): the hook is installed with the
  // engine as its context, so a thread that runs several equalizers encodes the group of the one
  // that installed it.
  std::vector<eq_pending_t>& pending = eq_pending(context);
  if (pending.empty()) {
    return nil;
  }
  // The previous flush's command buffer has been waited for before a new group is accumulated.
  eq_flush_recycle();

  const unsigned n_sym = static_cast<unsigned>(pending.size());
  unsigned       first = 0;
  bool           any_batch = false;
  id<MTLComputePipelineState> used_pipeline = nil;
  eq_batch_diag_t& diag = eq_batch_diag();
  diag.flushes.fetch_add(1, std::memory_order_relaxed);
  diag.symbols.fetch_add(n_sym, std::memory_order_relaxed);
  while (first != n_sym) {
    const eq_pending_t& head = pending[first];
    // The hop's plan and the plan index of this run's first symbol: a gathered run is described by the plan,
    // and the extension asks the plan whether a symbol can be read in place (see same_gather).
    const ch_gather_desc* gather_run_plan = head.gather.is_valid() ? head.gather.desc : nullptr;
    const unsigned        first_plan_index =
        (gather_run_plan != nullptr) ? (head.gather.symbol - gather_run_plan->symbols[0].symbol) : 0u;
    // The subcarrier the run's symbols start at: a property of the hop's ALLOCATION, which the plan carries
    // (the run's first symbol is the authority - every symbol of a direct run has to agree with it).
    const unsigned run_subc_base =
        (gather_run_plan != nullptr) ? gather_run_plan->symbols[first_plan_index].subc_base : 0u;
    // Whether EVERY symbol this run has taken so far can be read straight out of the grid: the condition
    // under which the run may keep growing across a hole (see same_gather).
    bool run_direct_ok = (gather_run_plan != nullptr) &&
                         eq_symbol_direct_readable(*gather_run_plan, first_plan_index, head.nof_re, run_subc_base);
    // Extend the run while geometry, noise path, scalings, noise variances and output strides match.
    unsigned n_run = 1;
    while (first + n_run != n_sym) {
      const eq_pending_t& next = pending[first + n_run];
      const eq_pending_t& prev = pending[first + n_run - 1];
      const bool same_geom = (next.nof_re == head.nof_re) && (next.nof_ports == head.nof_ports) &&
                             (next.nof_layers == head.nof_layers) && (next.mmse == head.mmse) &&
                             (next.noise_var == head.noise_var) && (next.tx_scaling == head.tx_scaling) &&
                             (next.h_scaling == head.h_scaling);
      // A run of device slices is NOT copied to the host (see eq_flush_hook) - their producer may still be
      // running, and only the GPU read, ordered through the queue, sees its writes - so the run needs ONE
      // buffer. It does NOT need evenly spaced slices: the batched kernel reads them through the run's own
      // per-symbol table (h_starts, batch 5f), which is why the offsets only have to stay in order - h_bytes
      // reaches through the LAST symbol's start, so an offset below the first one would underflow that
      // reach. Until dev doc 6.58 this clause also demanded a fixed step, and that demand is what broke a
      // hop's symbols into three runs at the DM-RS symbols the estimator still publishes slices for.
      const bool same_h = (next.h.layer_stride == head.h.layer_stride) &&
                          (next.h_on_device == head.h_on_device) &&
                          (!next.h_on_device ||
                           ((next.h.buffer == head.h.buffer) && (next.h.offset >= prev.h.offset)));
      // \name The run's output stride, which depends on WHICH outputs the run writes.
      ///
      /// The two-stage route writes the equalized symbols and their noise, so what has to stay uniform
      /// is their per-symbol step (\c same_strides below). The FUSED route writes the caller's LLRs and
      /// its post-equalization noise variances, so BOTH of those steps have to be uniform - and the
      /// equalized symbols are not written at all.
      ///@{
      const ptrdiff_t llr_step_prev = head.fused ? (static_cast<const char*>(next.llrs) - static_cast<const char*>(prev.llrs)) : 0;
      const ptrdiff_t llr_step_head =
          head.fused ? (static_cast<const char*>(pending[first + 1].llrs) - static_cast<const char*>(head.llrs)) : 0;
      const bool same_llr_stride = (next.llrs != nullptr) && (prev.llrs != nullptr) && (llr_step_prev > 0) &&
                                   (llr_step_prev == llr_step_head);
      const ptrdiff_t nv_step_prev = head.fused ? (static_cast<const char*>(next.nv) - static_cast<const char*>(prev.nv)) : 0;
      const ptrdiff_t nv_step_head =
          head.fused ? (static_cast<const char*>(pending[first + 1].nv) - static_cast<const char*>(head.nv)) : 0;
      const bool same_nv_stride = (next.nv != nullptr) && (prev.nv != nullptr) && (nv_step_prev > 0) &&
                                  (nv_step_prev == nv_step_head);
      const bool same_strides =
          head.fused
              ? (same_llr_stride && same_nv_stride)
              : ((static_cast<const char*>(next.eq) - static_cast<const char*>(prev.eq)) ==
                     (static_cast<const char*>(pending[first + 1].eq) - static_cast<const char*>(head.eq)) &&
                 (static_cast<const char*>(next.nv) - static_cast<const char*>(prev.nv)) ==
                     (static_cast<const char*>(pending[first + 1].nv) - static_cast<const char*>(head.nv)) &&
                 (next.eq != nullptr) && (next.nv != nullptr));
      ///@}
      // A run is either entirely fused or entirely two-stage: the same inputs produce different
      // outputs on the two routes, so a mixed run would leave half of them unwritten. A fused run
      // carries ONE modulation, because the kernel branches on it once for the whole dispatch.
      const bool same_route = (next.fused == head.fused) && (next.mod == head.mod);
      const bool same_sigma = (std::memcmp(next.sigma2, head.sigma2, head.nof_ports * sizeof(float)) == 0);
      // The received symbols of the run must come from the same place: either every symbol was staged by the
      // caller, or every one of them is read off the device grid through the same plan. A GATHERED run must
      // also be consecutive in the grid (the gather enters the hop's tap table at the run's first symbol and
      // walks it symbol by symbol), while a run read IN PLACE (dev doc 6.48) names each symbol's own row and
      // may therefore cross a hole - but only while every symbol of the run stays readable in place
      // (dev doc 6.58: a hop whose DM-RS symbols carry no data never submits them, so the symbols a run
      // carries skip those rows, and the hole is what used to end the run).
      const bool consecutive_sym = (next.gather.symbol == head.gather.symbol + n_run);
      // NOTE the plan index: `first_plan_index + n_run` is the NEXT SYMBOL OF THE HOP only while the run is
      // consecutive. Across a hole the pending list skips grid symbols, so the symbol about to join the run
      // is the one its OWN gather entry names - taking the arithmetic shortcut here asked the plan about a
      // DM-RS symbol (which is not dense), and the run stopped at every hole with `first_break=gather`
      // (measured on the corpus before this was fixed).
      const unsigned next_plan_index =
          (gather_run_plan != nullptr) ? (next.gather.symbol - gather_run_plan->symbols[0].symbol) : 0u;
      const bool next_direct_ok =
          (gather_run_plan != nullptr) &&
          eq_symbol_direct_readable(*gather_run_plan, next_plan_index, head.nof_re, run_subc_base);
      const bool same_gather =
          next.gather.is_valid() == head.gather.is_valid() &&
          (!head.gather.is_valid() ||
           ((next.gather.desc == head.gather.desc) && (consecutive_sym || (run_direct_ok && next_direct_ok))));
      if (!same_geom || !same_h || !same_strides || !same_sigma || !same_gather || !same_route) {
        eq_batch_note_break(!same_geom  ? "geometry"
                            : !same_h   ? "estimates"
                            : !same_strides ? "strides"
                            : !same_sigma   ? "sigma2"
                            : !same_gather  ? "gather"
                                            : "route");
        break;
      }
      // A fused run reaches its later symbols through one byte stride into the caller's LLR buffer, so
      // the whole run has to stay inside the allocation of its first symbol: symbols that happen to sit
      // at a uniform distance in DIFFERENT allocations would pass the stride test and then be written
      // past the end of the buffer object that backs the first one, which the GPU does silently (the
      // demapper's flush hook documents the same trap, measured offline).
      if (head.fused && (head.llrs != nullptr)) {
        const size_t run_llr = (static_cast<size_t>(n_run) * static_cast<size_t>(llr_step_head)) +
                               (static_cast<size_t>(head.nof_re) * llr_bytes_per_re(head.mod));
        if (run_llr > allocation_bytes_left(head.llrs)) {
          eq_batch_note_break("llr span");
          break;
        }
      }
      run_direct_ok = run_direct_ok && next_direct_ok;
      ++n_run;
    }
    diag.runs.fetch_add(1, std::memory_order_relaxed);
    if (n_run > 1) {
      diag.batched_runs.fetch_add(1, std::memory_order_relaxed);
    }
    eq_batch_note_run(n_run);

    // Group staging: h [symbol][port][layer][re], y [symbol][port][re], one sigma2 array per run.
    // The eq stride belongs to the TWO-STAGE route alone (a fused run writes no equalized symbols);
    // the nv stride is needed by both, because the fused kernel keeps the post-equalization noise
    // variance as an output too (see ocudu_lane_fused.metal).
    const size_t h_stride = static_cast<size_t>(head.nof_ports) * head.nof_layers * head.nof_re;
    const size_t y_stride = static_cast<size_t>(head.nof_ports) * head.nof_re;
    const unsigned eq_stride_elems =
        (!head.fused && (n_run > 1)) ? static_cast<unsigned>((static_cast<const char*>(pending[first + 1].eq) -
                                                              static_cast<const char*>(head.eq)) /
                                                             2 / sizeof(float))
                                     : 0;
    const unsigned nv_stride_elems =
        (n_run > 1) ? static_cast<unsigned>((static_cast<const char*>(pending[first + 1].nv) -
                                             static_cast<const char*>(head.nv)) /
                                            sizeof(float))
                    : 0;
    // A run whose estimates were produced on the device is read THERE, with the per-symbol offset
    // step the kernel applies through h_layer_stride (see the run predicate): copying it to the host
    // would read a buffer whose producing dispatch may not have completed - the host has no wait
    // that covers it - and the equalization would run on whatever was there.
    const bool h_device_run = pending[first].h_on_device;
    // A run whose received symbols are read off the device grid is gathered THERE too: the caller
    // planned the hop (ch_gather_desc), so the elements are copied out of the grid by a dispatch of
    // this same command buffer instead of by one memcpy per port per symbol here. The run predicate
    // made sure every symbol of the run shares the plan.
    const bool        gather_run = pending[first].gather.is_valid();
    const ch_gather_desc* gather_plan = gather_run ? pending[first].gather.desc : nullptr;
    // The run's entry point into the hop's tap table: only a gathered run has one.
    const unsigned first_symbol =
        gather_run ? (pending[first].gather.symbol - gather_plan->symbols[0].symbol) : 0u;
    // Dev doc 6.47 variant A: when the run's symbols ARE the grid's own consecutive subcarriers, the
    // gather would copy bytes onto themselves - the equalization reads the grid in place instead, and
    // the run costs one dispatch less. Decided BEFORE the staging is allocated, because a direct run
    // needs no y staging at all.
    // The plan index of every symbol of the run, in run order (see eq_direct_grid_run: a run may cross a hole,
    // so these are the entries its own pending symbols name, not first_symbol + k).
    unsigned run_plan_index[eq_max_run_symbols] = {};
    if (gather_run) {
      for (unsigned k = 0; (k != n_run) && (k != eq_max_run_symbols); ++k) {
        run_plan_index[k] = pending[first + k].gather.symbol - gather_plan->symbols[0].symbol;
      }
    }
    unsigned   direct_subc = 0;
    const bool direct_grid = gather_run && eq_direct_grid_run(*gather_plan,
                                                              run_plan_index,
                                                              n_run,
                                                              head.nof_ports,
                                                              head.nof_re,
                                                              direct_subc);
    const unsigned direct_first_symbol = direct_grid ? gather_plan->symbols[run_plan_index[0]].symbol : 0u;
    // The run predicate only lets a run cross a grid hole while every symbol of it is readable in place
    // (see same_gather), so a run that is NOT consecutive can only be here as a direct run. The gather's tap
    // table is indexed by consecutive plan symbols, so a gathered run with a hole would read the wrong
    // symbols - fail loudly rather than quietly equalize the wrong resource elements.
    for (unsigned k = 1; (k < n_run) && gather_run; ++k) {
      ocudu_assert(direct_grid || (pending[first + k].gather.symbol == pending[first].gather.symbol + k),
                   "A gathered run must be consecutive in the grid (see the run predicate).");
    }
    auto* h_alloc = static_cast<cbf16_t*>(compat::aligned_alloc(compat::page_size(), h_stride * n_run * sizeof(cbf16_t)));
    auto* y_alloc = direct_grid
                        ? nullptr
                        : static_cast<cbf16_t*>(compat::aligned_alloc(compat::page_size(), y_stride * n_run * sizeof(cbf16_t)));
    auto* s_alloc = static_cast<float*>(compat::aligned_alloc(compat::page_size(), head.nof_ports * sizeof(float)));
    if ((h_alloc == nullptr) || ((y_alloc == nullptr) && !direct_grid) || (s_alloc == nullptr)) {
      compat::aligned_free(h_alloc);
      compat::aligned_free(y_alloc);
      compat::aligned_free(s_alloc);
      return nil;
    }
    if (gather_run && !direct_grid && !eq_gather_tables(engine, enc, *gather_plan)) {
      compat::aligned_free(h_alloc);
      compat::aligned_free(y_alloc);
      compat::aligned_free(s_alloc);
      return nil;
    }
    for (unsigned k = 0; k != n_run; ++k) {
      if (!h_device_run) {
        std::memcpy(h_alloc + k * h_stride,
                    static_cast<const cbf16_t*>(pending[first + k].h.buffer) + pending[first + k].h.offset,
                    h_stride * sizeof(cbf16_t));
      }
      if (!gather_run) {
        std::memcpy(y_alloc + k * y_stride, pending[first + k].y, y_stride * sizeof(cbf16_t));
      }
    }
    equalizer_metal_engine::ch_est_binding h_run_binding =
        h_device_run ? pending[first].h : equalizer_metal_engine::ch_est_binding(h_alloc);
    equalize_params_t params = make_params(h_run_binding,
                                                 head.nof_re,
                                                 head.nof_ports,
                                                 head.nof_layers,
                                                 head.mmse,
                                                 head.noise_var,
                                                 head.tx_scaling,
                                                 head.h_scaling);
    eq_strides_t strides{};
    strides.nof_symbols = n_run;
    strides.h_stride    = static_cast<unsigned>(h_stride);
    strides.eq_stride   = eq_stride_elems;
    strides.nv_stride   = nv_stride_elems;
    // WHERE each symbol's received samples start, relative to the y binding (dev doc 6.58):
    //   * a run read IN PLACE is bound at its first symbol's row and names every later symbol's own row, so
    //     a run that skips the DM-RS symbols a hop never submits still reads each data symbol where it is
    //     (before this table the run had ONE stride, and that is what kept such a run from existing);
    //   * a staged or gathered run is PACKED - one symbol after another in the run's own staging region,
    //     by nof_ports * nof_re elements (the gather writes exactly that layout: see its kernel).
    for (unsigned k = 0; k != n_run; ++k) {
      if (k >= eq_max_run_symbols) {
        break; // a run never spans more symbols than the table holds (the flush batches at most 14)
      }
      strides.y_starts[k] =
          direct_grid ? (gather_plan->symbols[run_plan_index[k]].symbol - direct_first_symbol) *
                            gather_plan->grid.symb_stride
                      : static_cast<unsigned>(k) * static_cast<unsigned>(y_stride);
    }
    for (unsigned k = 0; k != n_run; ++k) {
      if (k >= eq_max_run_symbols) {
        break; // a run never spans more symbols than the table holds (the flush batches at most 14)
      }
      // WHERE this symbol's estimates are, which depends on who produced them (batch 5f found this;
      // the table used to carry the caller's offsets in both cases):
      //   * a run read on the DEVICE is read where the estimator published it - the absolute start of
      //     its own RE layout, which is what the caller's binding names;
      //   * a run STAGED on the host was copied into the packed run buffer by the loop above, one
      //     symbol after another, so its symbols step by h_stride - NOT by the offsets they had in
      //     the caller's buffers. Using those made every symbol of a batched run read the FIRST one's
      //     estimates (measured: 11 of 12 symbols differ from the per-symbol path in the unit test).
      strides.h_starts[k] = h_device_run ? pending[first + k].h.offset
                                         : (static_cast<unsigned>(k) * static_cast<unsigned>(h_stride));
    }
    std::memcpy(s_alloc, head.sigma2, head.nof_ports * sizeof(float));

    // The estimates are wrapped where they live: the host staging of a staged run, or the buffer the
    // estimator produced them in for a device run (which the kernel then reads through the queue).
    //
    // The per-symbol starts come from the estimator, NOT from a stride: a symbol carrying DM-RS
    // holds fewer data REs, so its slice is shorter and the next one starts at an irregular
    // distance (72, 108, 72, ... elements). One stride cannot describe that, so the run carries the
    // starts in a table and h_bytes reaches through the LAST symbol's own start.
    const unsigned h_last  = (n_run > 1) ? pending[first + n_run - 1].h.offset : h_run_binding.offset;
    const size_t   h_bytes = ch_est_binding_bytes(h_run_binding, head.nof_ports, head.nof_layers, head.nof_re) +
                           static_cast<size_t>(h_last - h_run_binding.offset) * sizeof(cbf16_t);
    // A gather dispatch fills the run's y region, so the binding must reach the end of its last
    // symbol - whose length is its own nof_re, not the run stride (a symbol is padded to the
    // dispatch's geometry, and the gather skips the tail).
    const size_t y_bytes = (gather_run && (n_run > 1))
                               ? ((static_cast<size_t>(n_run) - 1) * y_stride +
                                  static_cast<size_t>(pending[first + n_run - 1].nof_re) * head.nof_ports) *
                                     sizeof(cbf16_t)
                               : y_stride * n_run * sizeof(cbf16_t);

    const size_t s_bytes  = static_cast<size_t>(head.nof_ports) * sizeof(float);
    const size_t eq_bytes = ((static_cast<size_t>(n_run) - 1) * eq_stride_elems + static_cast<size_t>(head.nof_re) * head.nof_layers) * 2 * sizeof(float);
    const size_t nv_bytes = ((static_cast<size_t>(n_run) - 1) * nv_stride_elems + static_cast<size_t>(head.nof_re) * head.nof_layers) * sizeof(float);

    wrapped_buffer b_h = wrap_buffer(engine, h_run_binding.buffer, h_bytes);
    // The received symbols are bound where they are: for a direct run that is the grid itself, at the
    // run's first symbol and the allocation's first subcarrier - the very elements the gather would
    // have copied into the staging buffer, in the very order (see eq_direct_grid_run).
    wrapped_buffer b_y;
    bool           y_grid_wrap_failed = false;
    if (direct_grid) {
      wrapped_buffer b_grid = wrap_buffer(engine, gather_plan->grid.base, grid_view_bytes(gather_plan->grid));
      if (b_grid.buffer == nil) {
        eq_direct_note_miss(eq_direct_miss::nobuf);
        y_grid_wrap_failed = true;
      } else {
        const size_t first_elem = static_cast<size_t>(direct_subc) +
                                  static_cast<size_t>(direct_first_symbol) * gather_plan->grid.symb_stride;
        b_y = wrapped_buffer{b_grid.buffer, b_grid.offset + first_elem * sizeof(cbf16_t)};
      }
    } else {
      b_y = wrap_buffer(engine, y_alloc, y_bytes);
    }
    wrapped_buffer b_s = wrap_buffer(engine, s_alloc, s_bytes);
    // The outputs. The post-equalization noise variances are written on BOTH routes (the two-stage
    // kernel and the fused one - see ocudu_lane_fused.metal), the equalized symbols only on the
    // two-stage one: binding a null destination would fail the no-copy wrap for a buffer that is not
    // written at all.
    wrapped_buffer b_nv = wrap_buffer(engine, head.nv, nv_bytes);
    wrapped_buffer b_eq;
    if (!head.fused) {
      b_eq = wrap_buffer(engine, head.eq, eq_bytes);
    }
    if (y_grid_wrap_failed || (b_h.buffer == nil) || (b_y.buffer == nil) || (b_s.buffer == nil) ||
        (b_nv.buffer == nil) || (!head.fused && (b_eq.buffer == nil))) {
      engine->last_call_no_copy = false;
      compat::aligned_free(h_alloc);
      compat::aligned_free(y_alloc);
      compat::aligned_free(s_alloc);
      return nil;
    }
    engine->last_call_no_copy = true;

    // The received symbols: when the run is NOT read in the grid, the gather dispatch reads them off
    // it into the run's y region, right before the equalization that consumes them. Both are
    // dispatches of this same command buffer and the gather has a pipeline of its own, so the burst's
    // barrier between pipelines orders the two - and the grid's producing FFT is ordered by the queue,
    // since the demodulator has already waited for every symbol of the slot before it reads the grid
    // on the host for the channel estimates. A direct run needs neither the dispatch nor the barrier:
    // it reads the grid exactly where the gather would have read it.
    if (gather_run && !direct_grid) {
      // Same family, same route (see the note below): the gather is a dispatch of THIS stage.
      metal::shared_burst::set_stage(metal::shared_burst::stage::equalizer);
      wrapped_buffer b_grid = wrap_buffer(engine, gather_plan->grid.base, grid_view_bytes(gather_plan->grid));
      if (b_grid.buffer == nil ||
          !eq_encode_gather_dispatch(enc,
                                     b_grid,
                                     b_y,
                                     *gather_plan,
                                     first_symbol,
                                     n_run,
                                     head.nof_ports,
                                     head.nof_re,
                                     eq_gather_taps(engine),
                                     eq_gather_entries(engine))) {
        engine->last_call_no_copy = false;
        compat::aligned_free(h_alloc);
        compat::aligned_free(y_alloc);
        compat::aligned_free(s_alloc);
        return nil;
      }
    }
    if (direct_grid) {
      eq_site_diag().y_direct.fetch_add(1, std::memory_order_relaxed);
      eq_direct_diag().direct.fetch_add(1, std::memory_order_relaxed);
    } else if (gather_run) {
      eq_direct_diag().gathered.fetch_add(1, std::memory_order_relaxed);
    }

    // A single-symbol run keeps the per-symbol kernel: it is the path every caller already
    // validates, while the batched kernel is the one that has to prove itself with a group.
    // Q9-F5 (dev doc 6.163): this is the route the AIR legs take (the equalizer accumulates and hands its
    // dispatches over through the flush hook), and it is the route on which the family name has to be set -
    // the non-deferred branch above sets it too, next to its own encoder(), but on this route that branch
    // never runs. Without this call the equalizer's dispatches kept whatever family was named last, which the
    // p133-p137 legs measured as the DEMAPPER's answer under OCUDU_LANE_ABLATE_STAGE=eq (91.4% of the
    // demapper's dispatches read as ablated while the equalizer read none).
    metal::shared_burst::set_stage(metal::shared_burst::stage::equalizer);
    id<MTLComputePipelineState> run_pipeline = (n_run > 1) ? eq_resources().pipeline_batch : eq_resources().pipeline;
    if (head.fused) {
      // ---- the FUSED route (metal_kernel_fusion M1) -----------------------------------------------
      //
      // One dispatch does what equalize_mxn_batch + demod_soft did in two, and the LLRs and the noise
      // variances are its outputs (the equalized symbol stays in registers). Everything above this
      // point is shared with the two-stage route on purpose: the
      // per-symbol estimate starts (h_starts), the y binding (staged, gathered or the grid itself) and
      // the per-port noise variances are exactly the ones the batch kernel would have read, so the
      // fused run computes the same thing on the same bytes and the only difference a leg can measure
      // is the structure it removes.
      //
      // The LLR byte step is the caller's own per-symbol slot pitch: the PUSCH demodulator's LLR
      // staging is page-aligned per symbol, which is what makes one dispatch able to write the whole
      // group (the same layout fact the demapper's own batched encoding rests on).
      if (head.nof_layers != 1) {
        // The caller gates on supports_fused_demapping(); if a layer count ever reached here the
        // demapper is NOT going to be called for these symbols, so failing loudly beats writing
        // half the soft bits.
        ocudu_assert(false, "The fused equalization route only covers one transmission layer.");
        return nil;
      }
      const uint32_t llr_stride = (n_run > 1) ? static_cast<uint32_t>(
                                                    static_cast<const char*>(pending[first + 1].llrs) -
                                                    static_cast<const char*>(head.llrs))
                                              : 0u;
      const size_t llr_bytes =
          (static_cast<size_t>(n_run) - 1) * llr_stride + static_cast<size_t>(head.nof_re) * llr_bytes_per_re(head.mod);
      // The mapping covers the ALLOCATION of the first destination, not the run: the length only has to
      // be re-requested when a different buffer comes along (see wrap_length).
      wrapped_buffer b_llrs = wrap_buffer(engine, head.llrs, wrap_length(head.llrs, llr_bytes));
      if (b_llrs.buffer == nil) {
        engine->last_call_no_copy = false;
        compat::aligned_free(h_alloc);
        compat::aligned_free(y_alloc);
        compat::aligned_free(s_alloc);
        return nil;
      }
      eq_site_diag().y_fused.fetch_add(1, std::memory_order_relaxed);
      used_pipeline = eq_encode_fused_dispatch(
          enc, b_h, b_y, b_s, b_llrs, b_nv, params, strides, llr_stride, head.mod, head.nof_re, n_run);
      if (used_pipeline == nil) {
        return nil;
      }
      if (n_run > 1) {
        ++engine->batch_dispatches;
      }
      eq_flush_state().inflight.push_back(h_alloc);
      if (y_alloc != nullptr) {
        eq_flush_state().inflight.push_back(y_alloc);
      }
      eq_flush_state().inflight.push_back(s_alloc);
      any_batch = true;
      first += n_run;
      continue;
    }
    // The estimates are bound at the buffer base and p.h_offset carries the run's first estimate:
    // the starts in the strides block are absolute within h_run_binding.buffer, and the kernel
    // subtracts p.h_offset from each. Binding h_run_binding.offset HERE as well applied that base
    // twice, so every run whose first estimate was not at 0 read its estimates from the wrong place.
    used_pipeline = eq_encode_batch_dispatch(enc,
                                             b_h,
                                             b_y,
                                             b_eq,
                                             b_nv,
                                             b_s,
                                             params,
                                             strides,
                                             0u,
                                             head.nof_re,
                                             n_run);
    if (used_pipeline == nil) {
      return nil;
    }
    if (n_run > 1) {
      ++engine->batch_dispatches;
    }

    // The group staging stays alive until the command buffer that reads it completes: it is
    // recycled by the next flush, which the caller only reaches after waiting (see wait()). A direct
    // run has no y staging to keep - its received symbols are the grid's own bytes.
    eq_flush_state().inflight.push_back(h_alloc);
    if (y_alloc != nullptr) {
      eq_flush_state().inflight.push_back(y_alloc);
    }
    eq_flush_state().inflight.push_back(s_alloc);
    any_batch = true;
    first += n_run;
  }

  pending.clear();
  (void)any_batch;
  return used_pipeline;
}

} // namespace

bool equalizer_metal_engine::enqueue_burst(const ch_est_binding& h,
                                          bool                  h_on_device,
                                          const void*           y,
                                          const void*           sigma2,
                                          void*                 eq,
                                          void*                 nv,
                                          unsigned              nof_re,
                                          unsigned              nof_ports,
                                          unsigned              nof_layers,
                                          bool                  mmse,
                                          float                 noise_var,
                                          float                 tx_scaling,
                                          float                 h_scaling,
                                          const gather_binding& gather)
{
  eq_engine_impl* engine = static_cast<eq_engine_impl*>(impl);
  if (engine == nullptr) {
    return false;
  }
  // \name Two encodings of the same dispatch.
  ///
  /// The batched form (the default) accumulates the symbols of a group and lets the flush hook encode
  /// them as ONE dispatch per run when the burst changes stage (the demapping) or commits; the
  /// caller's inputs are read at that point, which is why they must stay alive until wait() - the
  /// contract the per-symbol path already has too.
  ///
  /// It reads each symbol's estimates at the start the ESTIMATOR published for it, not at a fixed
  /// stride: a symbol carrying DM-RS holds fewer data REs, so the starts step by 72, 108, 72, ...
  /// elements (see eq_batch_kernel_probe for the controlled comparison, and enqueue_burst_batch_at
  /// for the contract). Reading them at one stride is what made the first air legs fail - 95% of
  /// the PUSCH blocks came back in error and the handset never attached.
  ///
  /// Escape hatch: OCUDU_EQ_DEFER_ENCODE=0 restores the per-symbol encoding, which encodes each
  /// symbol where it is submitted. Both are bit-exact against each other: the recorded capture
  /// replays to the same 6380 LLR bytes either way, and the over-the-air link is healthy with the
  /// batched form (RRC setup completes, the session attaches, the ping goes through, and the PUSCH
  /// block error rate sits at the same level as the per-symbol chain).
  ///@{
  static const bool defer_encode = []() {
    const char* env = std::getenv("OCUDU_EQ_DEFER_ENCODE");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  if (defer_encode) {
    // A thread can accumulate for several engines over its lifetime (a worker creating one
    // demodulator after another). The burst only carries ONE pending hook, so work accumulated for
    // another engine must be handed over before this one installs its own - otherwise the new hook
    // would look for its own (empty) list and the earlier group would never reach the GPU.
    if ((metal::shared_burst::flush_hook_context() != nullptr) &&
        (metal::shared_burst::flush_hook_context() != engine)) {
      (void)metal::shared_burst::flush_pending();
    }
    eq_pending(engine).push_back({h,
                                  h_on_device,
                                  gather,
                                  y,
                                  sigma2,
                                  eq,
                                  nv,
                                  nullptr, // llrs: the two-stage route writes eq/nv, not LLRs
                                  0,       // mod: no demapping on this route
                                  false,   // fused
                                  nof_re,
                                  nof_ports,
                                  nof_layers,
                                  mmse,
                                  noise_var,
                                  tx_scaling,
                                  h_scaling});
    metal::shared_burst::set_flush_hook(engine, &eq_flush_hook);
    return true;
  }
  {
    metal::shared_burst::set_stage(metal::shared_burst::stage::equalizer);
    id<MTLComputeCommandEncoder> enc = metal::shared_burst::encoder(eq_resources().pipeline);
    if (enc == nil) {
      return false;
    }
    const size_t h_bytes  = ch_est_binding_bytes(h, nof_ports, nof_layers, nof_re);
    const size_t y_bytes  = static_cast<size_t>(nof_ports) * nof_re * sizeof(cbf16_t);
    const size_t s_bytes  = static_cast<size_t>(nof_ports) * sizeof(float);
    const size_t eq_bytes = static_cast<size_t>(nof_layers) * nof_re * 2 * sizeof(float);
    const size_t nv_bytes = static_cast<size_t>(nof_layers) * nof_re * sizeof(float);
    wrapped_buffer b_h = wrap_buffer(engine, h.buffer, h_bytes);
    wrapped_buffer b_y = wrap_buffer(engine, y, y_bytes);
    wrapped_buffer b_s = wrap_buffer(engine, sigma2, s_bytes);
    wrapped_buffer b_eq = wrap_buffer(engine, eq, eq_bytes);
    wrapped_buffer b_nv = wrap_buffer(engine, nv, nv_bytes);
    if (b_h.buffer == nil || b_y.buffer == nil || b_s.buffer == nil || b_eq.buffer == nil || b_nv.buffer == nil) {
      engine->last_call_no_copy = false;
      return false;
    }
    engine->last_call_no_copy         = true;
    const equalize_params_t params =
        make_params(h, nof_re, nof_ports, nof_layers, mmse, noise_var, tx_scaling, h_scaling);
    [enc setBuffer:b_h.buffer offset:b_h.offset atIndex:0];
    [enc setBuffer:b_y.buffer offset:b_y.offset atIndex:1];
    [enc setBuffer:b_eq.buffer offset:b_eq.offset atIndex:2];
    [enc setBuffer:b_nv.buffer offset:b_nv.offset atIndex:3];
    [enc setBytes:&params length:sizeof(params) atIndex:4];
    [enc setBuffer:b_s.buffer offset:b_s.offset atIndex:5];
    [enc dispatchThreads:MTLSizeMake(nof_re, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
    metal::shared_burst::count_dispatch(metal::shared_burst::stage::equalizer);
    eq_site_diag().single.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  ///@}
}

bool equalizer_metal_engine::supports_fused()
{
  // The pipeline is created once, under the resource mutex, by whichever engine initialises first.
  // A caller asks this BEFORE it commits a group to the fused route, so the answer has to be read the
  // same way the encoder will read it - and it is: both look at the same loaded pipeline.
  std::lock_guard<std::mutex> lock(eq_resources_mutex());
  return eq_resources().pipeline_fused != nil;
}

bool equalizer_metal_engine::enqueue_fused(const ch_est_binding& h,
                                           bool                  h_on_device,
                                           const void*           y,
                                           const void*           sigma2,
                                           void*                 llrs,
                                           void*                 nv,
                                           unsigned              mod,
                                           unsigned              nof_re,
                                           unsigned              nof_ports,
                                           unsigned              nof_layers,
                                           float                 tx_scaling,
                                           const gather_binding& gather)
{
  eq_engine_impl* engine = static_cast<eq_engine_impl*>(impl);
  if ((engine == nullptr) || (llrs == nullptr) || (nv == nullptr) || !supports_fused()) {
    return false;
  }
  // The fused kernel is the single-layer 1 x P combiner (see ocudu_lane_fused.metal): its L == 1
  // branch is what the equalizer's own kernel documents as algorithm-independent, which is why no
  // mmse/noise_var is carried here.
  if ((nof_layers != 1) || (nof_ports == 0) || (nof_ports > equalizer_metal_engine::max_ports)) {
    return false;
  }
  // The kernel implements QPSK, 16QAM and 64QAM (the demapper engine's ids: 0, 1 and 2). The
  // caller's predicate already refused everything else; this is the cheap second gate, because the
  // run's bits-per-RE accounting and the kernel's own branch have to agree on the modulation.
  if (mod > 2u) {
    return false;
  }
  // A thread can accumulate for several engines over its lifetime; hand the previous engine's work
  // over before this one installs its own hook (see enqueue_burst).
  if ((metal::shared_burst::flush_hook_context() != nullptr) &&
      (metal::shared_burst::flush_hook_context() != engine)) {
    (void)metal::shared_burst::flush_pending();
  }
  eq_pending(engine).push_back({h,
                                h_on_device,
                                gather,
                                y,
                                sigma2,
                                nullptr, // eq: the fused kernel keeps the equalized symbol in registers
                                nv,
                                llrs,
                                mod,
                                true,    // fused
                                nof_re,
                                nof_ports,
                                nof_layers,
                                false, // mmse: the single-layer path does not branch on the algorithm
                                0.0F,  // noise_var: not read by either stage of the fused kernel
                                tx_scaling,
                                1.0F});
  metal::shared_burst::set_flush_hook(engine, &eq_flush_hook);
  return true;
}

bool equalizer_metal_engine::enqueue_burst_batch(const ch_est_binding& h,
                                                const void* y,
                                                const void* sigma2,
                                                void*       eq,
                                                void*       nv,
                                                unsigned    nof_re,
                                                unsigned    nof_symbols,
                                                unsigned    h_symbol_stride,
                                                unsigned    y_symbol_stride,
                                                unsigned    eq_symbol_stride,
                                                unsigned    nv_symbol_stride,
                                                unsigned    nof_ports,
                                                unsigned    nof_layers,
                                                bool        mmse,
                                                float       noise_var,
                                                float       tx_scaling,
                                                float       h_scaling)
{
  // Uniform layout: the per-symbol starts are h.offset plus a multiple of the stride.
  std::vector<unsigned> starts(nof_symbols + 1u, h.offset);
  for (unsigned k = 0; k != nof_symbols; ++k) {
    starts[k] = h.offset + k * h_symbol_stride;
  }
  // The estimates of the LAST symbol define how far the binding has to reach.
  const size_t h_bytes =
      ch_est_binding_bytes(h, nof_ports, nof_layers, nof_re) +
      static_cast<size_t>((nof_symbols > 1) ? (starts[nof_symbols - 1] - h.offset) : 0u) * sizeof(cbf16_t);
  ch_est_binding h_run = h;
  h_run.buffer         = h.buffer;
  return enqueue_burst_batch_at(h_run,
                                span<const unsigned>(starts.data(), nof_symbols),
                                y,
                                sigma2,
                                eq,
                                nv,
                                nof_re,
                                y_symbol_stride,
                                eq_symbol_stride,
                                nv_symbol_stride,
                                nof_ports,
                                nof_layers,
                                mmse,
                                noise_var,
                                tx_scaling,
                                h_scaling);
}

bool equalizer_metal_engine::enqueue_burst_batch_at(const ch_est_binding& h,
                                                    ocudu::span<const unsigned> h_starts,
                                                    const void*           y,
                                                    const void*           sigma2,
                                                    void*                 eq,
                                                    void*                 nv,
                                                    unsigned              nof_re,
                                                    unsigned              y_symbol_stride,
                                                    unsigned              eq_symbol_stride,
                                                    unsigned              nv_symbol_stride,
                                                    unsigned              nof_ports,
                                                    unsigned              nof_layers,
                                                    bool                  mmse,
                                                    float                 noise_var,
                                                    float                 tx_scaling,
                                                    float                 h_scaling,
                                                    const gather_binding& gather)
{
  const unsigned nof_symbols = static_cast<unsigned>(h_starts.size());
  if (nof_symbols == 0) {
    return false;
  }
  eq_engine_impl* engine = static_cast<eq_engine_impl*>(impl);
  if ((engine == nullptr) || (nof_symbols == 0)) {
    return false;
  }
  metal::shared_burst::set_stage(metal::shared_burst::stage::equalizer);
  id<MTLComputeCommandEncoder> enc = metal::shared_burst::encoder(eq_resources().pipeline_batch);
  if (enc == nil) {
    return false;
  }
  // The bound estimate range reaches through the LAST symbol's own start: the starts are the
  // estimator's, so a stride cannot describe them.
  const size_t h_bytes = static_cast<size_t>(h_starts[nof_symbols - 1]) *
                             static_cast<size_t>(nof_ports) * nof_layers * sizeof(cbf16_t) +
                         static_cast<size_t>(nof_ports) * nof_layers * nof_re * sizeof(cbf16_t);
  const size_t y_bytes  = static_cast<size_t>(nof_ports) *
                          ((static_cast<size_t>(nof_symbols) - 1) * y_symbol_stride + nof_re) * sizeof(cbf16_t);
  const size_t s_bytes  = static_cast<size_t>(nof_ports) * sizeof(float);
  const size_t eq_bytes = ((static_cast<size_t>(nof_symbols) - 1) * eq_symbol_stride + nof_re * nof_layers) * 2 *
                          sizeof(float);
  const size_t nv_bytes = ((static_cast<size_t>(nof_symbols) - 1) * nv_symbol_stride + nof_re * nof_layers) *
                          sizeof(float);

  wrapped_buffer b_h = wrap_buffer(engine, h.buffer, h_bytes);
  wrapped_buffer b_y = wrap_buffer(engine, y, y_bytes);
  wrapped_buffer b_s = wrap_buffer(engine, sigma2, s_bytes);
  wrapped_buffer b_eq = wrap_buffer(engine, eq, eq_bytes);
  wrapped_buffer b_nv = wrap_buffer(engine, nv, nv_bytes);
  if (b_h.buffer == nil || b_y.buffer == nil || b_s.buffer == nil || b_eq.buffer == nil || b_nv.buffer == nil) {
    engine->last_call_no_copy = false;
    return false;
  }
  engine->last_call_no_copy          = true;
  const equalize_params_t params =
      make_params(h, nof_re, nof_ports, nof_layers, mmse, noise_var, tx_scaling, h_scaling);
  eq_strides_t strides{};
  strides.nof_symbols = nof_symbols;
  strides.eq_stride   = eq_symbol_stride;
  strides.nv_stride   = nv_symbol_stride;
  for (unsigned k = 0; k != nof_symbols; ++k) {
    strides.h_starts[k] = (k < eq_max_run_symbols) ? h_starts[k] : 0u;
    // This entry is handed the caller's own arrays, which are PACKED one symbol after another (see the
    // contract this method documents), so the per-symbol starts are the uniform stride they always were.
    strides.y_starts[k] = static_cast<unsigned>(k) * y_symbol_stride;
  }
  [enc setBuffer:b_h.buffer offset:b_h.offset atIndex:0];
  [enc setBuffer:b_y.buffer offset:b_y.offset atIndex:1];
  [enc setBuffer:b_eq.buffer offset:b_eq.offset atIndex:2];
  [enc setBuffer:b_nv.buffer offset:b_nv.offset atIndex:3];
  [enc setBytes:&params length:sizeof(params) atIndex:4];
  [enc setBuffer:b_s.buffer offset:b_s.offset atIndex:5];
  [enc setBytes:&strides length:sizeof(strides) atIndex:6];
  [enc dispatchThreads:MTLSizeMake(nof_re, nof_symbols, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
  metal::shared_burst::count_dispatch(metal::shared_burst::stage::equalizer);
    eq_site_diag().run.fetch_add(1, std::memory_order_relaxed);
  ++engine->batch_dispatches;
  return true;
}

bool equalizer_metal_engine::burst_open()
{
  return metal::shared_burst::open();
}

bool equalizer_metal_engine::burst_commit()
{
  return metal::shared_burst::commit();
}

bool equalizer_metal_engine::burst_wait_committed()
{
  return metal::shared_burst::wait_committed();
}

bool equalizer_metal_engine::commit_batch()
{
  eq_engine_impl* engine = static_cast<eq_engine_impl*>(impl);
  if (engine == nullptr || engine->batch_cb == nil) {
    return false;
  }
  id<MTLCommandBuffer>         cmd_buf = engine->batch_cb;
  id<MTLComputeCommandEncoder> enc     = engine->batch_enc;
  engine->batch_cb  = nil;
  engine->batch_enc = nil;
  engine->batch_n   = 0;

  [enc endEncoding];
  // The GPU-time probe must be armed before commit (Metal asserts otherwise).
  metal::shared_queue::arm_gpu_time(cmd_buf, metal::shared_queue::queue_kind::back_end, "equalizer");
  [cmd_buf commit];
  eq_stats_commit();
  engine->outstanding.push_back(cmd_buf);
  return true;
}

bool equalizer_metal_engine::wait_committed()
{
  eq_engine_impl* engine = static_cast<eq_engine_impl*>(impl);
  if (engine == nullptr || engine->outstanding.empty()) {
    return true;
  }
  std::vector<id<MTLCommandBuffer>> outstanding;
  outstanding.swap(engine->outstanding);
  bool ok = true;
  for (id<MTLCommandBuffer> cmd_buf : outstanding) {
    [cmd_buf waitUntilCompleted];
    eq_stats_wait();
    if (cmd_buf.status != MTLCommandBufferStatusCompleted) {
      ocudulog::fetch_basic_logger("PHY").error("Metal equalizer: command buffer failed with status {}",
                                                static_cast<unsigned long>(cmd_buf.status));
      ok = false;
    }
    if (cmd_buf.GPUStartTime > 0.0 && cmd_buf.GPUEndTime > 0.0) {
      engine->last_gpu_us = (cmd_buf.GPUEndTime - cmd_buf.GPUStartTime) * 1e6;
    }
  }
  return ok;
}

bool equalizer_metal_engine::flush_batch()
{
  eq_engine_impl* engine = static_cast<eq_engine_impl*>(impl);
  if (engine == nullptr || engine->batch_cb == nil) {
    return false;
  }
  id<MTLCommandBuffer>         cmd_buf = engine->batch_cb;
  id<MTLComputeCommandEncoder> enc     = engine->batch_enc;
  engine->batch_cb  = nil;
  engine->batch_enc = nil;
  engine->batch_n   = 0;

  [enc endEncoding];
  // The GPU-time probe must be armed before commit (Metal asserts otherwise).
  metal::shared_queue::arm_gpu_time(cmd_buf, metal::shared_queue::queue_kind::back_end, "equalizer");
  [cmd_buf commit];
  eq_stats_commit();
  // Register the command buffer and drain every outstanding one through the same path the deferred
  // entry point uses, so both the accounting and the wait cover the whole chain.
  engine->outstanding.push_back(cmd_buf);
  const bool ok = wait_committed();
  if (cmd_buf.status == MTLCommandBufferStatusCompleted) {
    if (cmd_buf.GPUStartTime > 0.0 && cmd_buf.GPUEndTime > 0.0) {
      engine->last_gpu_us = (cmd_buf.GPUEndTime - cmd_buf.GPUStartTime) * 1e6;
    } else {
      engine->last_gpu_us = 0.0;
    }
  }
  return ok;
}

unsigned equalizer_metal_engine::batch_size() const
{
  const eq_engine_impl* engine = static_cast<const eq_engine_impl*>(impl);
  return engine != nullptr ? engine->batch_n : 0;
}

bool equalizer_metal_engine::equalize(const ch_est_binding& h,
                                      const void* y,
                                      const void* sigma2,
                                      void*       eq,
                                      void*       nv,
                                      unsigned    nof_re,
                                      unsigned    nof_ports,
                                      unsigned    nof_layers,
                                      bool        mmse,
                                      float       noise_var,
                                      float       tx_scaling,
                                      float       h_scaling)
{
  // Compatibility wrapper: one dispatch per command buffer.
  if (!begin_batch()) {
    return false;
  }
  if (!enqueue(h, y, sigma2, eq, nv, nof_re, nof_ports, nof_layers, mmse, noise_var, tx_scaling, h_scaling)) {
    flush_batch();
    return false;
  }
  return flush_batch();
}

bool equalizer_metal_engine::last_call_used_no_copy() const
{
  const eq_engine_impl* engine = static_cast<const eq_engine_impl*>(impl);
  return engine != nullptr ? engine->last_call_no_copy : false;
}

unsigned equalizer_metal_engine::batch_dispatch_count() const
{
  auto* engine = static_cast<eq_engine_impl*>(impl);
  return (engine == nullptr) ? 0 : engine->batch_dispatches;
}

equalizer_metal_engine::batch_diag equalizer_metal_engine::batch_diagnostics() const
{
  // One process-wide set of counters, like the [metal_stats] report: the flush hook is a free
  // function that a thread-local burst calls, so it has no engine instance to count on.
  batch_diag             d;
  const eq_batch_diag_t& c = eq_batch_diag();
  d.flushes      = c.flushes.load(std::memory_order_relaxed);
  d.symbols      = c.symbols.load(std::memory_order_relaxed);
  d.runs         = c.runs.load(std::memory_order_relaxed);
  d.batched_runs = c.batched_runs.load(std::memory_order_relaxed);
  d.max_run      = c.max_run.load(std::memory_order_relaxed);
  const char* brk = c.first_break.load(std::memory_order_relaxed);
  d.first_break  = (brk == nullptr) ? "" : brk;
  return d;
}

void equalizer_metal_engine::reset_batch_diagnostics()
{
  eq_batch_diag_t& c = eq_batch_diag();
  c.flushes.store(0, std::memory_order_relaxed);
  c.symbols.store(0, std::memory_order_relaxed);
  c.runs.store(0, std::memory_order_relaxed);
  c.batched_runs.store(0, std::memory_order_relaxed);
  c.max_run.store(0, std::memory_order_relaxed);
  c.first_break.store(nullptr, std::memory_order_relaxed);
}

double equalizer_metal_engine::last_gpu_wait_us() const
{
  const eq_engine_impl* engine = static_cast<const eq_engine_impl*>(impl);
  return engine != nullptr ? engine->last_gpu_us : 0.0;
}

} // namespace metal
} // namespace ocudu
