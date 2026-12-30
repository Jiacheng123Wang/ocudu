// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "ocudu_metal_burst.h"

#include "ocudu_metal_lane_clock.h"
#include "ocudu_metal_lane_probe.h"
#include "ocudu_metal_queue.h"
#include "ocudu/phy/phy_pipeline_report.h"

#include "ocudu/ocudulog/ocudulog.h"
#include "ocudu/phy/phy_pipeline_grid_ready.h"
#include "ocudu/support/executors/paced_task_executor.h"
#include "ocudu/support/executors/stall_site.h"
#include "ocudu/support/macos_compat.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <vector>

using namespace ocudu;

namespace ocudu {
namespace metal {

namespace {

/// \brief The PACED COMMIT GATE: one thread on the slot grid that issues the lane's commits (plan doc §11.26).
///
/// WHY THIS EXISTS, in one measurement. The first version of the pacing put the WHOLE hop on the grid-timed
/// thread, and it could not keep its own cadence: a hop's wall time is ~1.5 ms (three slots, of which ~700 us
/// is the deferred burst's window), so the thread was still inside a task when the next tick arrived and 38% of
/// the ticks were lost (p238: 1238 ticks/s per thread against the 2000/s the grid defines). What the leg was
/// built to do - make the COMMIT INSTANTS periodic - does not need the hop on that thread at all. The commit is
/// one line, `[cb commit]`, measured at 14-47 us; a thread that only issues it can keep every tick with two
/// orders of magnitude to spare.
///
/// WHAT IS HANDED OVER, EXACTLY. Only `[cb commit]`. Everything around it stays on the committing thread,
/// because the readings there are thread_local and would land in the wrong lane record if they moved:
/// `lane_clock.mark_lane_commit()` (the lane's own timeline), `gpu_lane_probe::register_commit()` (the lane
/// residency) and the Q9-F commit ticket. The buffer can be committed from any thread - Metal command buffers
/// are not thread-affine once the encoder is closed, and the queue's order is the commit order, which the
/// gate's FIFO preserves.
///
/// THE ELASTIC BAND APPLIES HERE TOO, and it is the same object: the gate is a `paced_task_executor`, so a
/// commit task is run inside [tick + lead, tick + lead + band] and a tick with nothing to commit is skipped and
/// counted. A commit that does not arrive inside the band is committed by its own thread (the hand-off returns
/// false) - the grid shapes WHEN a commit can land, it never loses one.
ocudu::paced_task_executor* the_commit_gate()
{
  static ocudu::paced_task_executor* gate    = nullptr;
  static bool                        decided = false;
  if (decided) {
    return gate;
  }
  decided = true;

  // The usual two keys (platform guard + env), so a leg with the knob off is byte-identical.
  const char* env = std::getenv("OCUDU_UL_PACED_COMMIT");
  if ((env == nullptr) || (env[0] == '\0') || ((env[0] == '0') && (env[1] == '\0'))) {
    return nullptr;
  }
  const auto env_us = [](const char* name, int64_t fallback) {
    const char* v = std::getenv(name);
    return ((v == nullptr) || (v[0] == '\0')) ? fallback : std::strtol(v, nullptr, 10);
  };
  const int64_t period_us = std::strtol(env, nullptr, 10);
  if (period_us <= 0) {
    std::fprintf(stderr, "[paced_commit] refusing OCUDU_UL_PACED_COMMIT=%s: the period must be > 0 us\n", env);
    return nullptr;
  }
  const int64_t lead_us  = env_us("OCUDU_UL_PACED_COMMIT_LEAD_US", 0);
  const int64_t wait_us  = env_us("OCUDU_UL_PACED_COMMIT_WAIT_US", period_us / 2);
  const int64_t threads  = std::max<int64_t>(1, env_us("OCUDU_UL_PACED_COMMIT_THREADS", 1));

  // The same period the lane clamp uses, so the gate's ticks and the grid describe one clock.
  ocudu::compat::lane_grid_set_slot_duration_ns(period_us * 1000);
  // Never destroyed: the threads must outlive every stage that hands them a commit, and the exit report reads
  // the object (see paced_task_executor's live registry - this is the case that registry was built for).
  gate = new ocudu::paced_task_executor("lane_commit",
                                        64,
                                        std::chrono::microseconds{period_us},
                                        std::chrono::microseconds{lead_us},
                                        std::chrono::microseconds{wait_us},
                                        static_cast<unsigned>(threads),
                                        os_thread_realtime_priority::max() - 2);
  // Both exit paths, once per process, however many components ask (the mapper asks for the same function when
  // its own knob is on).
  ocudu::register_exit_report(ocudu::paced_task_executor::report_all_live);
  std::fprintf(stderr,
               "[paced_commit] OCUDU_UL_PACED_COMMIT=%lldus: the lane's command-buffer commits are issued by "
               "%lld grid-paced thread(s) \"lane_commit\" (lead=%lldus, band=%lldus - clamped below the "
               "period); grid %s. Declare its reservation with "
               "OCUDU_SCHED_TIME_CONSTRAINT=lane_commit=<period>/<computation>/<constraint>\n",
               static_cast<long long>(period_us),
               static_cast<long long>(threads),
               static_cast<long long>(lead_us),
               static_cast<long long>(wait_us),
               ocudu::compat::lane_grid_enabled() ? "ARMED (ticks follow the radio)" : "NOT armed (ticks follow this process's own clock)");
  return gate;
}

/// The budget a committing thread gives the gate before it commits the buffer itself: two periods covers the
/// wait for the next tick plus the band, with room for a descheduled gate thread.
int64_t commit_gate_timeout_us()
{
  const char* env = std::getenv("OCUDU_UL_PACED_COMMIT");
  return ((env == nullptr) || (env[0] == '\0')) ? 0 : 3 * std::strtol(env, nullptr, 10);
}

} // namespace


/// How many hand-over records are kept. A record now lives until its grid has been PRODUCED (so a late
/// reader can be told "already written" rather than "unknown"), which is why this is a few slots of history
/// rather than a handful of entries: at ~1000 slots/s, 256 covers a quarter of a second - far more than the
/// one slot a consumer can be late by - and the bound still stops a hop that never runs from growing it.
///
/// Read PER CALL rather than cached: OCUDU_D1_HANDED_BOUND is a diagnostic override and the arm that uses it
/// has to move the bound inside one process (see the header for why the bound cannot be reached otherwise).
size_t shared_burst::handed_capacity()
{
  const char* env = std::getenv("OCUDU_D1_HANDED_BOUND");
  if (env == nullptr) {
    return 256;
  }
  const unsigned long value = std::strtoul(env, nullptr, 10);
  return (value != 0) ? static_cast<size_t>(value) : 256;
}

/// \brief The Metal end of the host-reader hook (include/ocudu/phy/phy_pipeline_grid_ready.h).
///
/// A HOST consumer of the resource grid - the PUCCH in all its formats, the SRS - asks here before it reads,
/// and the answer covers both shapes of a slot: the lane's commit when a hop claimed the block, and a commit
/// the consumer performs itself when nobody did (a PUCCH-only slot, where nothing else would ever write that
/// grid). Installed once, on first use.
bool grid_ready_wait_hook(const void* storage, uint64_t slot, uint32_t timeout_ms)
{
  (void)timeout_ms; // the bound lives in ensure_grid_produced(); the registry owns the production fence
  return shared_burst::ensure_grid_produced(storage, slot);
}

/// \brief The Metal end of the hand-over's counters (see grid_handover_counts).
///
/// The same numbers the exit-time `[metal_stats] dft handover` line prints, but readable WHILE the run is
/// still going - which is the only way a harness can refuse to believe its own comparison after the
/// mechanism it meant to exercise did nothing (5.9.19).
void grid_handover_counts_hook(grid_handover_counts& out)
{
  const metal::shared_burst::handed_counters hand = metal::shared_burst::handed_stats();
  out.installed        = true;
  out.handed           = hand.handed;
  out.taken            = hand.taken;
  out.superseded       = hand.superseded;
  out.evicted          = hand.evicted;
  out.evicted_unproduced = hand.evicted_unproduced;
  out.over_bound         = hand.over_bound;
  out.fallback_commits = hand.fallback_commits;
  out.late_commits     = hand.late_commits;
  out.late_commits_time = hand.late_commits_time;
  out.not_found        = hand.grid_not_found;
  out.unproduced       = hand.unproduced;
  out.ready_timeouts   = hand.ready_timeouts;
}

/// \brief The Metal end of the non-blocking claim (see grid_ready_hook::claim()).
///
/// It IS grid_production_generation(): the device consumer's own entry point - claim the block, commit it
/// when nobody else will, and hand back the generation to encode a wait on. The harness reaches it through
/// the hook so that a plain C++ tool can reach it at all.
uint64_t grid_ready_claim_hook(const void* storage, uint64_t slot)
{
  return metal::shared_burst::grid_production_generation(storage, slot);
}

/// \brief The Metal end of the slot's hop plan (see slot_hop_plan_hook).
///
/// THREAD-LOCAL, and that is the point: a slot's hops run in order on one lane thread
/// (max_pusch_and_srs_concurrency is 1), so the plan of the slot being processed is exactly the plan of the
/// thread processing it. Layer 1 only records it - nothing reads it yet (design document 5.9.43).
namespace {
struct slot_hop_plan_t {
  uint64_t slot      = 0;
  unsigned hop_count = 0;
  unsigned hop_index = 0;
};
slot_hop_plan_t& slot_hop_plan()
{
  static thread_local slot_hop_plan_t plan;
  return plan;
}
} // namespace

void slot_hop_plan_set_hook(uint64_t slot, unsigned hop_count, unsigned hop_index)
{
  slot_hop_plan().slot      = slot;
  slot_hop_plan().hop_count = hop_count;
  slot_hop_plan().hop_index = hop_index;
}

/// \brief The Metal end of the pool-dry reap hook (include/ocudu/phy/phy_pipeline_grid_ready.h, Q9-A).
///
/// The LOWER PHY calls this from the thread that is about to park on an empty receive pool. It is the one
/// caller the registry cannot reach on its own: a parked receive thread deposits nothing, so the "check at
/// every entry point" rule has no entry point to run at, and the blocks holding the pool stay unclaimed for
/// as long as the stall lasts (measured on `p08-conc2`: 5.945 s).
void handover_reap_hook_impl(handover_reap_hook::reap_reason why)
{
  shared_burst::reap_unclaimed_now(why);
}

const bool grid_ready_hook_installed = []() {
  slot_hop_plan_hook::install(&slot_hop_plan_set_hook);
  grid_ready_hook::install(&grid_ready_wait_hook);
  grid_ready_hook::install_counts(&grid_handover_counts_hook);
  grid_ready_hook::install_claim(&grid_ready_claim_hook);
  handover_reap_hook::install(&handover_reap_hook_impl);
  return true;
}();

namespace {

/// Per-thread burst state (see the header for why it is thread local).
struct burst_state {
  id<MTLCommandBuffer>              cb       = nil;
  id<MTLComputeCommandEncoder>      enc      = nil;
  id<MTLComputePipelineState>       pipeline = nil;
  unsigned                          n        = 0;
  void*                             flush_ctx  = nullptr;
  shared_burst::flush_hook_t        flush_hook = nullptr;
  /// Grid-production fence this thread's NEXT command buffer must wait for, before any of its dispatches
  /// (see shared_burst::set_grid_wait()). Consumed when the buffer is created.
  uint64_t                          grid_wait  = 0;
  /// Q9-C: the stage-fence generation THIS thread's hop handed out (see set_stage_wait()). Consumed by the
  /// next burst_ensure_open(); 0 = nothing published, which keeps the old "newest generation" rule.
  uint64_t                          stage_wait = 0;
  std::vector<id<MTLCommandBuffer>> outstanding; // committed through this thread, not waited yet
  /// What the buffer this burst commits carries, for the lane probe's busy split (see set_commit_label()).
  ocudu::metal::gpu_lane_probe::stage commit_label = ocudu::metal::gpu_lane_probe::stage::equalizer_demapper;

  /// True when THIS burst is an ablated one (see ablate_next_burst): its dispatches are bound to the
  /// no-op pipeline and its buffer carries the "ablated" label, so the report keeps the two apart.
  /// The decision is taken at the burst's FIRST encoder() call, not when a buffer is created: on the
  /// merged route the lane's buffer is ADOPTED (shared_burst::adopt) rather than created here, and the
  /// first version of this switch only decided on the created path - measured on p80, where one hop in
  /// eight should have been ablated and exactly ONE was (n=1).
  bool ablate_this_burst  = false;
  bool ablate_this_decided = false;

  /// Which STAGE's dispatches are being encoded right now (see ablate_stage_mask()): the ablation arm
  /// replaces one family's kernels at a time (OCUDU_LANE_ABLATE_STAGE), and this is how the binding site
  /// knows which family the pipeline it is about to bind belongs to. Set EXPLICITLY by each stage right
  /// before it opens its encoder - `count_dispatch()` also refreshes it, but that call happens next to the
  /// dispatch, i.e. AFTER the binding decision, so it cannot be the authority.
  shared_burst::stage current_stage = shared_burst::stage::other;

  /// \name Q9-F5 (dev doc 6.163): WHO the next counted dispatch belongs to, and whether that family is the one
  /// under test. ONE writer per dispatch: whoever encodes the dispatch declares itself here (the stages'
  /// non-deferred path sets it with set_stage(); a deferred route sets it when it hands its dispatches over;
  /// the front end sets it at its own binding site), and count_dispatch() reads it.
  ///
  /// WHY NOT A FLAG DERIVED FROM THE BINDING. Three implementations tried to work out the answer from
  /// shared_burst::encoder()'s binding - which is where the no-op pipeline is really installed - and the five
  /// legs p133-p137 measured why that cannot work: THE BINDING DOES NOT KNOW WHOSE DISPATCH IT IS. On the
  /// merged route the demapper's encoder() call first runs the flush of the DEFERRED EQUALIZATION, so the
  /// binding that happens there is the equalizer's; a flag written from the binding then answers for the
  /// wrong family, and the legs read exactly that (equalizer binds=0 while its own `eq_batch sites` counted
  /// 19237 dispatches; under STAGE=eq the demapper wore the equalizer's answer at 91.4%; under STAGE=demap
  /// the demapper wore the NEW stage's answer at 0%). A coverage counter that can disagree with the lane's own
  /// dispatch census is worse than no counter - removing exactly that class of doubt is why it exists
  /// (dev doc 6.161(2)).
  ///@{
  bool stage_ablated = false;
  ///@}

  ~burst_state()
  {
    // A thread that leaves with an open burst (an incomplete burst, or a stage that bailed out
    // before anything was committed) must still close its encoder: releasing it unfinished aborts
    // in the Metal validation layer.
    if (enc != nil) {
      [enc endEncoding];
      enc = nil;
    }
    cb = nil;
  }
};

burst_state& state()
{
  static thread_local burst_state s;
  return s;
}

/// The ABLATION pipeline (see shared_burst::set_ablation_pipeline) - PROCESS-WIDE on purpose.
///
/// Why not in burst_state: that one is `thread_local` (the burst belongs to the thread that encodes it),
/// so a pipeline installed by whichever thread initialised the demod engine would be invisible to the
/// threads that actually encode the stages' dispatches. The first version of this knob did exactly that
/// and would have ablated nothing; dev doc 6.132 records it next to the null leg it was found on.
std::atomic<void*> g_ablation_pipeline{nullptr}; // __bridge'd: kept alive by g_ablation_owner below
std::atomic<uint64_t> g_burst_index{0};          ///< how many bursts have been opened, for 1-in-N ablation
std::mutex                                    g_ablate_mutex;   ///< guards the per-buffer decisions below

/// One decision per command buffer, with the ticket that says WHICH insertion it is.
///
/// The ticket exists because the table is bounded (see ablate_table_max): an address is handed out again by
/// Metal once a buffer is gone, so when the oldest entry is evicted, "erase this address" would erase the
/// LIVE decision of a newer buffer that happens to sit at the same address. Comparing tickets makes the
/// eviction erase only what it inserted.
struct ablate_decision {
  bool     ablated = false;
  uint64_t ticket  = 0;
  /// WHICH stage families this buffer's arm asked for (see ablate_stage_mask()). 0 on a delivery buffer.
  /// Recorded per buffer rather than read from the environment at binding time because the arm is 1-in-N:
  /// the delivery buffers of the same run must stay exactly what they were, and a later environment change
  /// (the tests do move knobs inside one process) must not retroactively re-label a decided buffer.
  unsigned mask = 0;
};
std::unordered_map<void*, ablate_decision> g_ablate_by_cb; ///< cbuf -> ablated?
std::deque<std::pair<void*, uint64_t>>     g_ablate_order; ///< insertion order of the keys above
uint64_t                                   g_ablate_ticket = 0;

/// How many decisions are retained. A decision only has to survive from a buffer's FIRST encoder() call to
/// its commit - two host-side acts of the same hop, microseconds to a couple of hundred microseconds apart -
/// so anything older than tens of thousands of buffers is an entry whose commit never asked: the buffers
/// that a stage encodes through shared_burst::encoder() and then commits under an engine's OWN label
/// (the estimator's `ce_weights`, the front end's `dft_front_end` before dev doc 6.140 taught it to forget).
/// Unbounded, those entries accumulate for a whole leg (~140k of them) and every one of them is a chance for
/// a later buffer to inherit a decision nobody made for it.
constexpr size_t ablate_table_max = 65536;

/// \name Q9-F5 (dev doc 6.162): WHICH stage family the ablation arm is allowed to replace.
///
/// WHY IT EXISTS. Until this, the arm was all-or-nothing per command buffer: `OCUDU_LANE_ABLATE=1` bound
/// EVERY stage's dispatches to the no-op kernel, which answers "is the price of this buffer a function of
/// what its dispatches do at all" but not "which family pays it" - and the second question is the one an
/// optimization can aim at. On the merged route the whole hop travels in ONE buffer whose 470.5us cannot be
/// split by any existing instrument (Metal gives timestamps per command buffer only, and this device has no
/// per-dispatch counter), so the family bill has to come from SUBTRACTION inside the delivery structure: the
/// same buffer, the same grids, the same bindings, the same fences and the same commit, with ONE family's
/// kernels replaced. Same key, same 1-in-N rule, so the delivery buffers of the same leg stay untouched.
///
/// The families are the four dispatch sources of a merged hop, i.e. the ones the dispatch census counted
/// (front end 1.32/hop + lane burst 4.00/hop = 5.32, dev doc 6.161(5)):
///   * `front_end` - the DFT engine's grid write, which owns its own encoder and asks through ablate_cb()
///     (dev doc 6.140; before that it was the ONE dispatch of a hop the arm could not reach, and p83's
///     "the window did not move" was uninterpretable for exactly that reason),
///   * `ce`/`eq`/`demap` - the three stage families that encode through shared_burst::encoder().
///
/// A mask of 0 means "every family", which is what an arm that does not name one gets - i.e. the historical
/// behaviour of every leg flown so far (p83, p84) is preserved bit for bit.
///@{
constexpr unsigned ablate_stage_front_end = 1u << 0u;
constexpr unsigned ablate_stage_ce        = 1u << 1u;
constexpr unsigned ablate_stage_eq        = 1u << 2u;
constexpr unsigned ablate_stage_demap     = 1u << 3u;
constexpr unsigned ablate_stage_all       = 0u; ///< the sentinel: no family named means every family

/// The mask named by OCUDU_LANE_ABLATE_STAGE, read ONCE (the arm is decided per buffer, and a knob that moved
/// under a running leg would make two buffers of one leg incomparable). Accepted spellings are the family
/// names joined by '|' or ',', plus `all`; an unknown name is reported and treated as `all` - a leg that
/// silently ablated nothing is worse than one that ablated everything, since the latter still shows up in the
/// counters. The name of each family is the key the dev doc and the leg command use.
unsigned parse_ablate_stage_mask()
{
  const char* env = std::getenv("OCUDU_LANE_ABLATE_STAGE");
  if (env == nullptr) {
    return ablate_stage_all;
  }
  unsigned    mask  = 0;
  const char* p     = env;
  bool        known = true;
  while (*p != '\0') {
    while ((*p == '|') || (*p == ',') || (*p == ' ')) {
      ++p;
    }
    const char* start = p;
    while ((*p != '\0') && (*p != '|') && (*p != ',') && (*p != ' ')) {
      ++p;
    }
    const size_t len = static_cast<size_t>(p - start);
    if (len == 0) {
      continue;
    }
    const std::string name(start, len);
    if (name == "all") {
      mask = ablate_stage_all;
    } else if (name == "front_end") {
      mask |= ablate_stage_front_end;
    } else if (name == "ce") {
      mask |= ablate_stage_ce;
    } else if (name == "eq") {
      mask |= ablate_stage_eq;
    } else if (name == "demap") {
      mask |= ablate_stage_demap;
    } else {
      known = false;
    }
  }
  if (!known) {
    std::fprintf(stderr,
                 "[metal_ablate] OCUDU_LANE_ABLATE_STAGE='%s' names a stage that does not exist "
                 "(front_end|ce|eq|demap|all) - treating it as `all` so the arm cannot pass silently\n",
                 env);
  }
  return mask;
}

unsigned ablate_stage_mask()
{
  static const unsigned mask = parse_ablate_stage_mask();
  return mask;
}

/// Whether \p mask asks for \p which. A mask of 0 (`all`, and the unset default) asks for every family.
bool mask_covers(unsigned mask, unsigned which)
{
  return (mask == ablate_stage_all) || ((mask & which) != 0u);
}

/// The mask a \c shared_burst::stage belongs to, for the binding site: \c other keeps the family last named
/// by count_dispatch()/set_stage() - the deferred flush sites bind a pipeline for dispatches that were
/// counted earlier, and `other` is also what the front end's own encoder reports (it is not on this route).
unsigned mask_of_stage(shared_burst::stage which)
{
  switch (which) {
    case shared_burst::stage::channel_estimator:
      return ablate_stage_ce;
    case shared_burst::stage::equalizer:
      return ablate_stage_eq;
    case shared_burst::stage::demapper:
      return ablate_stage_demap;
    case shared_burst::stage::other:
    default:
      return 0u;
  }
}

/// The name of \p mask as the report and the leg commands spell it: `all` for 0, else the families joined by
/// '+' in the order the census lists them.
std::string ablate_mask_name(unsigned mask)
{
  if (mask == ablate_stage_all) {
    return "all";
  }
  std::string name;
  if ((mask & ablate_stage_front_end) != 0u) {
    name += "front_end";
  }
  if ((mask & ablate_stage_ce) != 0u) {
    name += (name.empty() ? "" : "+");
    name += "ce";
  }
  if ((mask & ablate_stage_eq) != 0u) {
    name += (name.empty() ? "" : "+");
    name += "eq";
  }
  if ((mask & ablate_stage_demap) != 0u) {
    name += (name.empty() ? "" : "+");
    name += "demap";
  }
  return name.empty() ? "none" : name;
}
///@}

/// \name Q9-F5 (dev doc 6.162): per-STAGE ablation counters - the coverage proof the arm never had.
///
/// THE DEFECT THIS CLOSES. `p84` read "every kernel replaced by a no-op and the buffer's window moved by
/// 1.5%", and that reading was then used to argue that the price of the buffer has nothing to do with what
/// its dispatches do. But nothing ever COUNTED the replacement: the only counter in the arm was the 1-in-N
/// burst index, so "all the kernels were replaced" was a reading of the CODE, not of the run - and the two
/// things that could falsify it (a dispatch that never passes through the binding site, a buffer whose
/// decision was never asked) were exactly what dev doc 6.161(2) found: the positive control was read on a
/// DIFFERENT label, and the front end's own buffer lost tens of microseconds while the buffer containing the
/// same transforms lost 7.1. Coverage is now a number per family, printed next to the window distribution it
/// is supposed to explain: a family whose `ablated` count is 0 while its window moved has NOT been measured.
///@{
struct ablate_coverage_t {
  std::atomic<uint64_t> binds[4]{};   ///< bind events per family (one per dispatch on these routes)
  std::atomic<uint64_t> ablated[4]{}; ///< of those, the ones that were really bound to the no-op kernel
  /// How many command buffers the arm decided to ablate (one per ablated hop, not per dispatch). Printed so a
  /// reader can divide the counts above by it and see the dispatches-per-buffer the arm actually worked on -
  /// the number the window distribution has to be read against.
  std::atomic<uint64_t> buffers{0};

  static size_t index_of(unsigned which)
  {
    switch (which) {
      case ablate_stage_front_end:
        return 0;
      case ablate_stage_ce:
        return 1;
      case ablate_stage_eq:
        return 2;
      case ablate_stage_demap:
        return 3;
      default:
        return 4; // never stored: callers pass one family at a time
    }
  }

  void count_bind(unsigned which, bool was_ablated)
  {
    const size_t i = index_of(which);
    if (i >= 4) {
      return;
    }
    binds[i].fetch_add(1, std::memory_order_relaxed);
    if (was_ablated) {
      ablated[i].fetch_add(1, std::memory_order_relaxed);
    }
  }
};

ablate_coverage_t& ablate_coverage()
{
  // Deliberately leaked, like the other reports: this one is printed from an atexit handler, which can run
  // after the static destructors of the translation unit that owns the counters.
  static ablate_coverage_t* c = new ablate_coverage_t();
  return *c;
}
///@}

/// \brief Whether the burst ABOUT TO BE OPENED is an ablated one.
///
/// 1-IN-N ON PURPOSE. Ablating every hop makes the uplink undecodable, and an undecodable uplink cannot be
/// ATTACHED to at all - measured on p79: the phone never got in. Ablating one hop in N keeps the link
/// alive (HARQ covers the lost ones) and the ablated buffers are told apart by their own label, so the two
/// populations never mix in the report.
bool ablate_next_burst()
{
  const char* env = std::getenv("OCUDU_LANE_ABLATE");
  if ((env == nullptr) || (std::strtoul(env, nullptr, 10) == 0)) {
    return false;
  }
  unsigned every = 1;
  if (const char* e = std::getenv("OCUDU_LANE_ABLATE_EVERY")) {
    const unsigned long v = std::strtoul(e, nullptr, 10);
    every = (v == 0ul) ? 1u : static_cast<unsigned>(v);
  }
  const uint64_t index = g_burst_index.fetch_add(1, std::memory_order_relaxed);
  return (every <= 1u) || ((index % every) == 0u);
}
/// \brief The ablation decision for ONE command buffer, keyed by the buffer itself.
///
/// Keyed on the buffer because the decision is made where the dispatches are ENCODED and read where the
/// buffer is COMMITTED, and on the merged route those are different threads (the estimator encodes the
/// adopted buffer, the lane commits it). The first two versions kept it in thread-local burst state and
/// measured one ablated hop instead of one in eight (p80), then none at all (p81) - dev doc 6.135.
bool ablation_for_cb(id<MTLCommandBuffer> cb, bool create)
{
  if (cb == nil) {
    return false;
  }
  void* key = (__bridge void*)cb;
  std::lock_guard<std::mutex> lock(g_ablate_mutex);
  auto it = g_ablate_by_cb.find(key);
  if (it != g_ablate_by_cb.end()) {
    return it->second.ablated;
  }
  if (!create) {
    return false;
  }
  const bool     on     = ablate_next_burst();
  const uint64_t ticket = ++g_ablate_ticket;
  // The mask is recorded even on a delivery buffer (as 0), and the annotation is told either way: the report
  // has to be able to say "this window carried these dispatches and NONE of them was ablated", which is the
  // sentence p84 could not support.
  const unsigned mask = on ? ablate_stage_mask() : 0u;
  if (on) {
    ablate_coverage().buffers.fetch_add(1, std::memory_order_relaxed);
  }
  g_ablate_by_cb[key] = ablate_decision{on, ticket, mask};
  g_ablate_order.emplace_back(key, ticket);
  while (g_ablate_order.size() > ablate_table_max) {
    const std::pair<void*, uint64_t> oldest = g_ablate_order.front();
    g_ablate_order.pop_front();
    auto stale = g_ablate_by_cb.find(oldest.first);
    if ((stale != g_ablate_by_cb.end()) && (stale->second.ticket == oldest.second)) {
      g_ablate_by_cb.erase(stale);
    }
  }
  return on;
}


void forget_ablation_for_cb(id<MTLCommandBuffer> cb)
{
  std::lock_guard<std::mutex> lock(g_ablate_mutex);
  g_ablate_by_cb.erase((__bridge void*)cb);
}

id<MTLComputePipelineState> g_ablation_owner = nil; ///< the strong reference, so the __bridge'd pointer stays valid

/// \brief The ABLATION pipeline, built lazily on first use (see shared_burst::set_ablation_pipeline).
///
/// Self-installing ON PURPOSE. The first version had the demod engine install it during its own init, and
/// that had two faults the offline tests caught before a leg did: burst_state is `thread_local`, so a
/// pipeline installed by the initialising thread was invisible to the threads that encode the stages; and
/// no offline test constructs that engine, so the knob could not be verified without a radio. Here the
/// pipeline is process-wide, built once on the first encoder() call, and any test that opens a burst with
/// OCUDU_LANE_ABLATE=1 exercises it.
id<MTLComputePipelineState> ablation_pipeline_lazy()
{
  id<MTLComputePipelineState> existing =
      (__bridge id<MTLComputePipelineState>)g_ablation_pipeline.load(std::memory_order_acquire);
  if (existing != nil) {
    return existing;
  }
  const char* env = std::getenv("OCUDU_LANE_ABLATE");
  if ((env == nullptr) || (std::strtoul(env, nullptr, 10) == 0)) {
    return nil;
  }
  static std::once_flag once;
  std::call_once(once, []() {
    id<MTLDevice> device = shared_queue::device();
    if (device == nil) {
      return;
    }
    // The no-op lives in the LANE's library (metal_kernel_fusion M3): the ablation arm is a DIAGNOSTIC
    // of the lane's stages, so it loads the same single library every lane engine loads. It used to
    // name the demapper's own library here, which stopped existing when the three were merged - and
    // because this resolver is only reached when OCUDU_LANE_ABLATE is set, the arm would have gone
    // quiet (a printed warning and no ablation) rather than fail loudly.
    NSMutableArray<NSString*>* candidates = [NSMutableArray arrayWithCapacity:4];
    [candidates addObject:@"ocudu_lane.metallib"];
    NSArray<NSString*>* args = [[NSProcessInfo processInfo] arguments];
    if (args.count > 0) {
      [candidates addObject:[[args[0] stringByDeletingLastPathComponent]
                                stringByAppendingPathComponent:@"ocudu_lane.metallib"]];
    }
    [candidates addObject:[[[NSFileManager defaultManager] currentDirectoryPath]
                              stringByAppendingPathComponent:@"ocudu_lane.metallib"]];
    // Walk UP from the working directory as well: a leg runs from the repository root (where the
    // generated metallib sits next to its .metal source), while a unit test runs from its own build
    // directory - and the first version of this resolver only checked the former, which is exactly how
    // the offline verification below found the plumbing was never reaching the pipeline.
    NSString* up = [[NSFileManager defaultManager] currentDirectoryPath];
    for (unsigned i = 0; i != 8; ++i) {
      [candidates addObject:[up stringByAppendingPathComponent:@"lib/phy/metal/ocudu_lane.metallib"]];
      NSString* parent = [up stringByDeletingLastPathComponent];
      if ([parent isEqualToString:up]) {
        break;
      }
      up = parent;
    }
    NSString* found = nil;
    for (NSString* path in candidates) {
      if ([[NSFileManager defaultManager] fileExistsAtPath:path]) {
        found = path;
        break;
      }
    }
    if (found == nil) {
      std::fprintf(stderr, "[metal_ablate] OCUDU_LANE_ABLATE=1 but ocudu_lane.metallib was not found - "
                           "the ablation is NOT in effect\n");
      return;
    }
    NSError*       error   = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:found] error:&error];
    id<MTLFunction> fn     = (library != nil) ? [library newFunctionWithName:@"lane_ablate_noop"] : nil;
    id<MTLComputePipelineState> pipeline =
        (fn != nil) ? [device newComputePipelineStateWithFunction:fn error:&error] : nil;
    if (pipeline == nil) {
      std::fprintf(stderr, "[metal_ablate] OCUDU_LANE_ABLATE=1 but the no-op pipeline could not be built\n");
      return;
    }
    g_ablation_owner = pipeline;
    g_ablation_pipeline.store((__bridge void*)pipeline, std::memory_order_release);
    std::fprintf(stderr,
                 "[metal_ablate] ABLATION ON: every deferred stage's dispatch is bound to "
                 "lane_ablate_noop. This run measures STRUCTURE, not a working link - expect every CRC to "
                 "fail.\n");
  });
  return (__bridge id<MTLComputePipelineState>)g_ablation_pipeline.load(std::memory_order_acquire);
}

/// Process-wide counters, printed once at exit when the probe is compiled in.
struct burst_stats_t {
  std::atomic<uint64_t> commits{0};
  std::atomic<uint64_t> waits{0};
  std::atomic<uint64_t> in_flight{0};
  std::atomic<uint64_t> in_flight_max{0};
  std::atomic<uint64_t> dispatches{0};
  std::atomic<uint64_t> eq_dispatches{0};
  std::atomic<uint64_t> demap_dispatches{0};
  std::atomic<uint64_t> ce_dispatches{0};
};

burst_stats_t& stats()
{
  static burst_stats_t s;
  return s;
}

#if defined(OCUDU_METAL_STATS)
void burst_stats_report()
{
  const burst_stats_t& s = stats();
  std::fprintf(stderr,
               "[metal_stats] burst commits=%llu waits=%llu max_in_flight=%llu dispatches=%llu "
               "(equalizer=%llu demapper=%llu channel_estimator=%llu)\n",
               static_cast<unsigned long long>(s.commits.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.waits.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.in_flight_max.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.dispatches.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.eq_dispatches.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.demap_dispatches.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.ce_dispatches.load(std::memory_order_relaxed)));
  // Q9-F5 (dev doc 6.162): the COVERAGE of the ablation arm, which is the number p84 never had. Printed only
  // when the arm is on (a delivery run has nothing ablated, and a line of zeros there would be read as a
  // reading), and per FAMILY: `binds` counts the dispatch bindings the arm saw for that family and `ablated`
  // how many of them it really replaced. A family with `binds=0` was never reached - so a window that "did
  // not move" for it says nothing, which is precisely the defect this counter removes.
  const char* ablate_env = std::getenv("OCUDU_LANE_ABLATE");
  if ((ablate_env != nullptr) && (std::strtoul(ablate_env, nullptr, 10) != 0)) {
    ablate_coverage_t& c = ablate_coverage();
    std::fprintf(stderr,
                 "[metal_stats] Q9-F5 ablation coverage (stage mask=%s, every N=%s, ablated buffers=%llu): "
                 "binds are dispatch bindings seen by the arm, ablated the ones really bound to the no-op "
                 "kernel; read the windows against the `merged_hop_ablated` rows of the Q9-F3 table\n",
                 ablate_mask_name(ablate_stage_mask()).c_str(),
                 (std::getenv("OCUDU_LANE_ABLATE_EVERY") != nullptr) ? std::getenv("OCUDU_LANE_ABLATE_EVERY")
                                                                     : "1",
                 static_cast<unsigned long long>(c.buffers.load(std::memory_order_relaxed)));
    const char* names[4] = {"front_end", "ce", "eq", "demap"};
    for (size_t i = 0; i != 4; ++i) {
      const uint64_t binds = c.binds[i].load(std::memory_order_relaxed);
      const uint64_t abl   = c.ablated[i].load(std::memory_order_relaxed);
      const double   pct   = (binds != 0u) ? (100.0 * static_cast<double>(abl) / static_cast<double>(binds)) : 0.0;
      std::fprintf(stderr,
                   "[metal_stats]   %-10s binds=%9llu ablated=%9llu (%.1f%%)%s\n",
                   names[i],
                   static_cast<unsigned long long>(binds),
                   static_cast<unsigned long long>(abl),
                   pct,
                   (binds == 0u) ? "  <- NOT REACHED: this family was never measured by this arm" : "");
    }
  }
}

void burst_stats_commit()
{
  burst_stats_t& s = stats();
  s.commits.fetch_add(1, std::memory_order_relaxed);
  const uint64_t nf = s.in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
  uint64_t       prev = s.in_flight_max.load(std::memory_order_relaxed);
  while (nf > prev && !s.in_flight_max.compare_exchange_weak(prev, nf, std::memory_order_relaxed)) {
  }
}

void burst_stats_wait()
{
  burst_stats_t& s = stats();
  s.waits.fetch_add(1, std::memory_order_relaxed);
  s.in_flight.fetch_sub(1, std::memory_order_acq_rel);
}

const bool burst_stats_registered = []() {
  std::atexit(burst_stats_report);
  register_p0_report(burst_stats_report);
  return true;
}();
#else
void burst_stats_commit() {}
void burst_stats_wait() {}
#endif

} // namespace

/// Creates the command buffer and its encoder when the burst is not open yet. Returns false when
/// the queue or the encoder could not be created; leaves the pipeline/number of dispatches alone.
/// \brief The FENCE-ABLATION arm of the lane probe (metal_kernel_fusion, 2026-10-07).
///
/// WHY IT EXISTS. Two air pairs and the whole M0 ablation series agree that a lane command buffer's
/// device window (`start -> end`) is hundreds of microseconds while the kernels inside it total a few
/// - and the series added to the lane probe on 2026-10-07 finally said WHICH hundreds: the MEDIAN
/// command buffer spends ~34 us in the queue and ~209 us inside the device. Removing the kernels does
/// not move that window (M0), so it is not arithmetic; the queue is a tail, not the median, so it is
/// not submission either. What is left is what the buffer WAITS FOR once it is running, and the one
/// thing every lane buffer waits for is encoded right here: the estimator's stage fence and the grid
/// production fence. This arm deletes exactly those two waits and nothing else, so the answer is a
/// difference of two windows measured by the same probe.
///
/// IT IS A MEASUREMENT, NOT A ROUTE. Without the stage fence the equalizer may read the estimator's
/// memory before it is written, so a run with this knob on is NOT a working radio and its CRCs mean
/// nothing - the same contract as OCUDU_LANE_ABLATE. Off by default, and the delivery path is
/// untouched: with the knob unset the two blocks below execute exactly as before.
///
/// The skipped fences are COUNTED and reported at exit: an arm that fires and is never counted is how
/// "the knob was on" gets believed without a reading.
static std::atomic<uint64_t>& fence_ablation_skipped()
{
  static std::atomic<uint64_t>* n = new std::atomic<uint64_t>(0);
  return *n;
}

static bool fence_ablation_enabled()
{
  static const bool enabled = []() {
    const char* env = std::getenv("OCUDU_LANE_ABLATE_FENCE");
    if ((env == nullptr) || (std::strtoul(env, nullptr, 10) == 0)) {
      return false;
    }
    std::fprintf(stderr,
                 "[metal_ablate_fence] OCUDU_LANE_ABLATE_FENCE=1: the lane's command buffers are committed "
                 "WITHOUT the estimator and grid-production waits. This run measures STRUCTURE (where a "
                 "buffer's device window goes), NOT a working link - the equalizer may read the estimator's "
                 "memory before it is written, so expect every CRC to fail.\n");
    std::atexit([]() {
      std::fprintf(stderr,
                   "[metal_ablate_fence] fences skipped: %llu command buffer(s) were committed without their "
                   "waits\n",
                   static_cast<unsigned long long>(fence_ablation_skipped().load(std::memory_order_relaxed)));
    });
    return true;
  }();
  return enabled;
}

/// Forward declaration: the split arm below CALLS this, and it is defined further down because the code it
/// needs (the fence encoding, the ablation decision) lives with the buffer lifecycle. Declaring it here keeps
/// the arm next to the fence arm it is the sibling of, instead of scattering the two measurement arms apart.
static bool burst_ensure_open(burst_state& s);

/// \brief The COMMAND-BUFFER-SPLIT arm of the lane probe (metal_kernel_fusion, 2026-10-07, B').
///
/// WHY IT EXISTS. Every lane hop commits ONE command buffer, and the lane probe's median says that buffer
/// spends ~209us inside the device while its kernels total a few microseconds (M0's ablation series) and its
/// queue time is a tail rather than a median. Four hypotheses have been falsified by four legs - the kernels,
/// the cross-buffer stage fence (mkf019), sibling-lane contention for the device (mkf022) and the price of a
/// dispatch boundary (~6.5us, mkf023) - and the platform will not supply a finer instrument: on this M4 Pro
/// `supportsCounterSampling(MTLCounterSamplingPointAtDispatchBoundary)` is NO, while `atStageBoundary` says
/// nothing new for a buffer that keeps one encoder from end to end.
///
/// WHAT IS LEFT TO MEASURE, AND WHY THIS ARM MEASURES IT. What remains inside that 209us is time the buffer
/// spends not running its dispatches - and the only such structure this route does not otherwise contain is a
/// COMMAND-BUFFER BOUNDARY. The delivery route crosses one per hop already (the estimator commits its own
/// buffer and the lane burst waits for it), but that crossing is confounded with everything else that differs
/// between two stages. This arm puts a second one INSIDE the lane's own burst, where nothing else changes, so
/// the difference between the arm and its control is the boundary and only the boundary.
///
/// THE FIRST HALF IS COMMITTED FENCELESS, AND THAT IS CORRECT RATHER THAN MERELY CONVENIENT. The lane burst
/// receives the estimator's stage fence and the grid-production fence when `burst_ensure_open()` creates it
/// (see there). A split leaves the second half reading only what the FIRST half of this same burst wrote, on
/// the same queue, where order comes from the commit order - so no new fence is owed. Encoding one anyway
/// would measure the fence INSTEAD of the boundary, which is the confusion mkf019 exists to prevent (there,
/// deleting the fence moved nothing on air: it is insurance, not cost).
///
/// IT IS A MEASUREMENT, NOT A ROUTE. Like OCUDU_LANE_ABLATE and OCUDU_LANE_ABLATE_FENCE this is structure only:
/// it changes where the host encodes, never what the device computes, so its LLRs must still be bit-identical
/// (checked offline) - but a delivery leg with it on is not the delivery shape, and `cbs/lane` (1.00 -> 2.00)
/// says so in its own report.
///
/// THE COUNT IS THE COVERAGE READING, and it is the one this workstream has learned to demand: an arm that
/// never fires reads exactly like an arm whose knob does nothing. A threshold larger than the burst's own
/// dispatch count fires never, so the exit report prints the number of splits AND says so explicitly rather
/// than leaving a zero to be interpreted.
static std::atomic<uint64_t>& lane_split_cb_count()
{
  static std::atomic<uint64_t>* n = new std::atomic<uint64_t>(0);
  return *n;
}

/// The dispatch index after which the lane's burst is split in two (0 = off). Read once, because a knob that
/// moved mid-leg would make two halves of one leg incomparable.
static unsigned lane_split_cb_after()
{
  static const unsigned after = []() {
    const char* env = std::getenv("OCUDU_LANE_SPLIT_CB");
    if (env == nullptr) {
      return 0U;
    }
    const unsigned n = static_cast<unsigned>(std::strtoul(env, nullptr, 10));
    if (n == 0) {
      return 0U;
    }
    std::fprintf(stderr,
                 "[metal_split_cb] OCUDU_LANE_SPLIT_CB=%u: the lane's burst is committed in TWO command "
                 "buffers, the first carrying the first %u dispatch(es) of the hop. This run measures the "
                 "PRICE OF A COMMAND-BUFFER BOUNDARY (one commit + one device-side buffer switch), NOT a "
                 "working route - expect `cbs/lane` to read 2.00 instead of 1.00. The split count is printed "
                 "at exit; if it is 0 the threshold never fired and this leg measures NOTHING (the failure "
                 "mode this workflow writes down: an arm that does not fire looks like a knob that did "
                 "nothing).\n",
                 n,
                 n);
    std::atexit([]() {
      const uint64_t splits = lane_split_cb_count().load(std::memory_order_relaxed);
      std::fprintf(stderr,
                   "[metal_split_cb] command buffers split: %llu%s\n",
                   static_cast<unsigned long long>(splits),
                   (splits == 0) ? "  <-- THE ARM NEVER FIRED: this leg carries no measurement of the "
                                   "boundary, whatever else it shows"
                                 : "");
    });
    return n;
  }();
  return after;
}

/// Splits the OPEN lane burst in two at the encoder level. Called from count_dispatch(), i.e. after exactly
/// one encoded dispatch, which is the only place the burst's own progress is known.
static void lane_split_cb_maybe(burst_state& bs)
{
  const unsigned after = lane_split_cb_after();
  if ((after == 0) || (bs.cb == nil) || (bs.n != after)) {
    return;
  }
  id<MTLCommandBuffer>         first = bs.cb;
  id<MTLComputeCommandEncoder> enc   = bs.enc;
  if (enc == nil) {
    // Nothing encoded into the buffer yet, so there is no boundary to place: the caller's dispatches would
    // have gone into a buffer with no encoder, which is a broken state this arm must not hide.
    return;
  }
  [enc endEncoding];
  // Registered under the burst's own label BEFORE the commit, exactly as the ordinary commit path does: the
  // probe resolves a command buffer against its own commit through this list, and a buffer that was committed
  // without being registered would be a lane holding a command buffer no reading accounts for.
  gpu_lane_probe::register_commit(first, bs.commit_label);
  // NO d1_trace() HERE, and that is not an omission: it is declared further down and is about the HANDED-OVER
  // block (which buffer the lane adopted, which one it committed), not about a buffer this arm created. This
  // arm's own coverage reading is the split counter, printed at exit.
  [first commit];
  burst_stats_commit();

  bs.cb       = [shared_queue::backend_queue() commandBuffer];
  bs.enc      = nil;
  bs.pipeline = nil;
  if (!burst_ensure_open(bs)) {
    // The first half is already committed and cannot be taken back, so the hop is lost either way; leaving the
    // burst closed is what makes the loss show up as a missing lane rather than as dispatches encoded into a
    // buffer nobody commits.
    bs.cb  = nil;
    bs.enc = nil;
    return;
  }
  // NO FENCE IS ENCODED ON THE SECOND HALF - see this arm's note. `bs.n` deliberately keeps counting, so the
  // threshold is crossed once per burst even when both halves are added up.
  lane_split_cb_count().fetch_add(1, std::memory_order_relaxed);
}

static bool burst_ensure_open(burst_state& s)
{
  if (s.cb != nil) {
    // An ADOPTED command buffer (shared_burst::adopt()): it exists, its fences are already encoded, and
    // this is where its encoder opens - the point where encoder() also inserts the stage barrier.
    if (s.enc == nil) {
      // A grid wait that is still pending here was set AFTER a buffer was already open, so it cannot be
      // encoded before this burst's dispatches - the one shape that would silently drop the ordering. It is
      // left pending for the next buffer and counted by the caller (see mmse_engine's grid_wait_unencoded).
      s.enc = [s.cb computeCommandEncoder];
      if (s.enc == nil) {
        s.cb       = nil;
        s.pipeline = nil;
        return false;
      }
      s.pipeline = nil;
      s.n        = 0;
    }
    return true;
  }
  id<MTLCommandQueue> queue = shared_queue::backend_queue();
  if (queue == nil) {
    return false;
  }
  s.ablate_this_burst   = false;
  s.ablate_this_decided = false;
  s.cb                  = [queue commandBuffer];
  if (s.cb != nil) {
    // Back-end stage fence (S-7g-19, Step 1'): the lane burst reads what the ESTIMATOR wrote - the
    // weights, the per-symbol estimates and the noise variance - and the estimator wrote it into a
    // command buffer of its own, committed as soon as it was encoded so that its GPU work overlaps
    // the host encoding this burst. Two command buffers of one queue only have their STARTS ordered,
    // so without this wait the equalizer could read the estimator's memory before it is written. The
    // wait covers the whole burst, and it targets the estimator command buffer of THIS hop, which was
    // committed before this burst (the receiving chain estimates first, then demodulates).
    // Q9-C: wait for THIS hop's own estimator generation when the estimator published one (it always does on
    // the routes that commit early - see mmse_engine: the signal and set_stage_wait() are issued together,
    // immediately before the commit that puts it ahead of this burst on the same queue). The global newest is
    // only the fallback for a route whose estimator ran synchronously on another thread or not at all.
    if (fence_ablation_enabled()) {
      // The arm (see its own note above): the waits are CONSUMED - so the state machines that set them
      // behave exactly as in a normal run - but nothing is encoded on the command buffer.
      //
      // THE COUNT IS PER COMMAND BUFFER, NOT PER PENDING WAIT. The first version of this counter
      // incremented only when \c stage_wait or \c grid_wait was non-zero here, and the first air leg
      // with the arm printed "fences skipped: 1" for 108,428 hops - because on that route the wait is
      // taken by the FALLBACK branch (the estimator publishes no own-generation for the burst to name,
      // so \c backend_stage_wait() waits for the global newest) and nothing was "pending" in this
      // variable at all. The arm had in fact removed one wait per hop; the instrument said otherwise,
      // which is the failure mode this workstream keeps writing down: an arm whose coverage is
      // under-reported reads as "the knob did nothing" when the answer is "the thing it removes does
      // not cost anything" - measured on leg mkf019 and corrected here.
      fence_ablation_skipped().fetch_add(1, std::memory_order_relaxed);
      s.stage_wait = 0;
      s.grid_wait  = 0;
    } else {
      {
        const uint64_t own_generation = s.stage_wait;
        s.stage_wait                  = 0;
        if (own_generation != 0) {
          const bool crossed = shared_queue::backend_stage_generation() != own_generation;
          (void)shared_queue::backend_stage_wait_generation(s.cb, own_generation);
          shared_queue::note_stage_fence_wait(/*own_generation=*/true, crossed);
        } else {
          (void)shared_queue::backend_stage_wait(s.cb);
          shared_queue::note_stage_fence_wait(/*own_generation=*/false, /*crossed=*/false);
        }
      }
      // Grid production (D1): this burst may belong to a hop that MISSED the hand-over, in which case the
      // resource grid it is about to read is produced by a block committed by SOMEONE ELSE (another
      // consumer's fallback, or the registry's sweep) and the two are only ordered if the commit happens
      // first (see shared_burst::grid_production_generation()). Encoded here, where the buffer is created
      // and before any dispatch, because a command-buffer-level wait cannot be expressed inside an
      // encoder - and because the CPU thread must NOT wait for it (design document 5.9.23).
      if (s.grid_wait != 0) {
        (void)shared_queue::grid_ready_encode_wait(s.cb, s.grid_wait);
        s.grid_wait = 0;
      }
    }
  }
  s.enc = (s.cb != nil) ? [s.cb computeCommandEncoder] : nil;
  if (s.enc == nil) {
    s.cb       = nil;
    s.pipeline = nil;
    return false;
  }
  s.pipeline = nil;
  s.n        = 0;
  return true;
}

id<MTLComputeCommandEncoder> shared_burst::encoder(id<MTLComputePipelineState> pipeline)
{
  burst_state& s = state();
  if (!burst_ensure_open(s)) {
    return nil;
  }

  // The ablation decision belongs to the burst, and this is the one place every stage of it passes
  // through - whether the buffer was created here or adopted from the front end (dev doc 6.133).

  // A stage that accumulated dispatches (instead of encoding one per call) hands them over here,
  // before the pipeline comparison below decides whether a stage barrier is needed: the barrier
  // must land after those dispatches and before the next stage reads what they wrote.
  if (s.flush_hook != nullptr) {
    shared_burst::flush_hook_t  hook = s.flush_hook;
    void*                       ctx  = s.flush_ctx;
    s.flush_hook                     = nullptr;
    s.flush_ctx                      = nullptr;
    id<MTLComputePipelineState> flushed = hook(ctx, s.enc);
    if (flushed != nil) {
      s.pipeline = flushed;
    }
  }

  if (s.pipeline != pipeline) {
    if (s.pipeline != nil) {
      // Stage boundary: the dispatches encoded so far (for example the equalization of a group)
      // wrote memory that the dispatches of the next stage (the demapping) read through a
      // different buffer object, so order them explicitly.
      [s.enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
    }
    // The ABLATION arm swaps only what the encoder BINDS: the bookkeeping (and therefore the stage
    // barriers, the fence structure and the dispatch grid each caller asks for) stays exactly what the
    // delivery path does, which is the whole point of the arm (dev doc 6.132).
    //
    // Q9-F5 (dev doc 6.162): WHICH family this binding belongs to comes from the burst's current stage, which
    // the stage itself set with set_stage() just before opening this encoder. NOTE this binding is used ONLY
    // to choose the pipeline: the COVERAGE counter does not read it, because a binding can be serving another
    // stage's dispatches (dev doc 6.163 - see count_dispatch()).
    const unsigned    family  = mask_of_stage(s.current_stage);
    const bool        on      = ablation_for_cb(s.cb, /*create=*/true);
    const bool        covered = on && mask_covers(ablate_mask_for_cb(s.cb), family);
    const id<MTLComputePipelineState> ablate = covered ? ablation_pipeline_lazy() : nil;
    // NOTE: the flag this arm counts dispatches with is NOT written here. It has exactly ONE writer per
    // route - set_stage() for the lane's stages, note_front_end_dispatch() for the front end - because this
    // binding site can be serving ANOTHER stage's dispatches: on the merged route the binding that happens
    // while the demapper opens its encoder is the flush of the DEFERRED equalization (the flush hook returns
    // the equalizer's pipeline), so writing the family decision from here labelled demapper dispatches with
    // the equalizer's answer. That is the defect the p133-p137 legs exposed and this comment prevents from
    // coming back: three implementations tried to derive the flag from the binding, and the binding does not
    // know whose dispatch it is.
    [s.enc setComputePipelineState:((ablate != nil) ? ablate : pipeline)];
    s.pipeline = pipeline;
  }
  return s.enc;
}

void shared_burst::note_front_end_dispatch(id<MTLCommandBuffer> cb, bool was_ablated)
{
  (void)cb; // the family counter is process-wide: a per-buffer split is not available (see the header)
  // The flag travels with the thread's burst, which is where the front end's OWN grid write is encoded: its
  // dispatch never reaches shared_burst::encoder() (the engine owns that encoder), so the binding site cannot
  // set the flag for it - this is that binding site.
  state().current_stage   = stage::other;
  state().stage_ablated   = was_ablated;
  // ... and the front end is also the one family whose dispatch does NOT reach count_dispatch(): it is the
  // engine's own encoder that writes the grid, and the engine never appends to the shared burst. So this is
  // where its count is taken - one call per grid write, whatever route produced it (dev doc 6.163).
  ablate_coverage().count_bind(ablate_stage_front_end, was_ablated);
}

bool shared_burst::open()
{
  burst_state& s = state();
  // A stage that accumulated dispatches (instead of encoding them) counts as an open burst even
  // before its first dispatch exists: the caller's wait() must still close and commit it.
  return (s.cb != nil) || (s.flush_hook != nullptr);
}

/// Lifecycle trace of a handed-over block (D1 diagnostics, 5.9.11): which command buffer the lane took over,
/// and which one it committed. Together with the deposit/done lines of the DFT engine and the take line of
/// the estimator, a block whose tokens never come back is missing exactly one of them - which is the
/// difference between "the adopter never committed it" and "it was committed and still did not complete".
static void d1_trace(const char* what, id<MTLCommandBuffer> cb)
{
  static std::atomic<unsigned> logged{0};
  // Silent under the CONTROL arm only, and capped at 64 lines either way: the lane's burst runs in every
  // mode, and a control leg does not need one line per hop. Since the knob's default moved to ON (5.9.49)
  // this trace is on by default - hence the cap, which is what keeps it from drowning an ordinary leg.
  if (!grid_handover_armed() || (logged.fetch_add(1, std::memory_order_relaxed) >= 64)) {
    return;
  }
  // The PHY logger at DEBUG level, like the rest of this family (5.9.69, 5.9.72): these were the last raw
  // stderr lines on the console. The cap below still counts CALLS rather than prints, so a leg that never
  // raises the level spends 64 relaxed increments and nothing else.
  //
  // The trade-off, stated where it bites: a leg whose chain breaks has no exit report, and these lines are how
  // the handshake's two ends were compared (5.9.11). That is what `--log.phy_level=debug` is for - the leg
  // being DIAGNOSED runs with it, rather than every leg printing 256 lines to keep the option open.
  auto& logger = ocudulog::fetch_basic_logger("PHY");
  if (logger.debug.enabled()) {
    logger.debug("[d1_handover] burst {} cb={}", what, fmt::ptr((__bridge const void*)cb));
  }
}

/// P0-1 (doc_chinese/phy_latency/gpu_phy_latency_optimization_design_and_implementation.md 6.2): the DIAGNOSTIC SPLIT.
///
/// On the production route the whole hop - the front end's transforms, the estimator, the equalization
/// and the demapping - is ONE command buffer, and Metal hands out GPU timestamps only per command
/// buffer, so `merged_hop` (~1030us, 97% of the lane's busy time) cannot be separated into its stages.
/// Per-dispatch counters are not available on this device (5.8.15 (1): only AtStageBoundary is
/// supported). This knob is the remaining way to read them: it stops adopting the front end's buffer,
/// COMMITS it as its own submission - so its GPU span is readable as the probe's `dft` stage, a stage
/// that has existed in gpu_lane_probe but was never registered - and continues the hop in a fresh
/// buffer ordered after it by a shared event.
///
/// OFF by default, and when off nothing about the submission changes. When ON the arm is a DIAGNOSTIC,
/// not a delivery: a hop then costs two command buffers per lane instead of one (so its `cbs/lane`
/// reads ~2 and V4 does not apply to it), and the front end's input buffers are released earlier
/// because its command buffer completes earlier - which is P2-E's subject, so an arm with this knob on
/// must not be compared against a merged arm for anything except the GPU-time split it exists to read.
static bool diag_split_enabled()
{
  static const bool on = []() {
    const char* v = std::getenv("OCUDU_LANE_DIAG_SPLIT");
    return (v != nullptr) && (std::atoi(v) != 0);
  }();
  return on;
}

/// The event the diagnostic split orders its two buffers with: the front end's buffer signals it, the
/// estimator's buffer waits for it. Process-wide and generation-counted, like the stage fence, because
/// the split only ever orders a buffer against the one just committed on the SAME thread.
static id<MTLSharedEvent> diag_split_event()
{
  static id<MTLSharedEvent> ev = nil;
  static std::once_flag     once;
  std::call_once(once, []() {
    id<MTLCommandQueue> q = shared_queue::backend_queue();
    ev                    = (q != nil) ? [q.device newSharedEvent] : nil;
  });
  return ev;
}

bool shared_burst::adopt(id<MTLCommandBuffer> cb)
{
  burst_state& s = state();
  if ((cb == nil) || (s.cb != nil)) {
    return false;
  }
  if (diag_split_enabled()) {
    id<MTLSharedEvent>  ev = diag_split_event();
    id<MTLCommandQueue> q  = shared_queue::backend_queue();
    // The REPLACEMENT buffer is opened BEFORE the front end's is committed. Measured 2026-09-24 by
    // read-only audit: the first version committed first and created second, so a failure to create the
    // replacement (resource exhaustion) fell through to the normal path with s.cb holding an
    // ALREADY-COMMITTED buffer - the caller would encode into it and the lane would commit it a second
    // time, which is a hard Metal error. The call site's own contract is safe (mmse_engine commits st.cb
    // only when adopt() returns false), so the defect lived purely on the creation-failure path, and a
    // diagnostic arm must degrade to the production shape rather than break the hop.
    id<MTLCommandBuffer> nb = ((ev != nil) && (q != nil)) ? [q commandBuffer] : nil;
    if (nb != nil) {
      static std::atomic<uint64_t> gen{0};
      const uint64_t               value = gen.fetch_add(1, std::memory_order_relaxed) + 1;
      // Order the two buffers, then commit the front end's one: a command-buffer-level signal has to be
      // encoded while the buffer is still open, and the GPU-time probe must be armed before the commit.
      [cb encodeSignalEvent:ev value:value];
      shared_queue::arm_gpu_time(cb, shared_queue::queue_kind::back_end, "split_dft");
      gpu_lane_probe::register_commit(cb, gpu_lane_probe::stage::dft);
      shared_queue::note_commit_order(cb);
      [cb commit];
      shared_burst::note_block_commit_issued(cb);
      burst_stats_commit();
      s.outstanding.push_back(cb);
      [nb encodeWaitForEvent:ev value:value];
      d1_trace("adopt-split", nb);
      s.cb       = nb;
      s.enc      = nil;
      s.pipeline = nil;
      s.n        = 0;
      return true;
    }
  }
  d1_trace("adopt", cb);
  // The buffer only: the encoder opens on the first encoder() call, which is also where the stage
  // barrier lands (see burst_ensure_open()), and its command-buffer-level fences stay as the stages
  // inside it encoded them.
  s.cb       = cb;
  s.enc      = nil;
  s.pipeline = nil;
  s.n        = 0;
  return true;
}

void shared_burst::set_ablation_pipeline(id<MTLComputePipelineState> pipeline)
{
  g_ablation_pipeline.store((__bridge void*)pipeline, std::memory_order_release);
}

bool shared_burst::ablate_cb(id<MTLCommandBuffer> cb)
{
  return ablation_for_cb(cb, /*create=*/true);
}

bool shared_burst::ablate_stage_for_cb(id<MTLCommandBuffer> cb, stage which)
{
  if (!ablation_for_cb(cb, /*create=*/true)) {
    return false;
  }
  // The decision's OWN mask, not the environment's: a buffer decided by an earlier 1-in-N draw under a
  // different knob value has to keep the arm it was given (the unit tests move knobs inside one process).
  //
  // `other` IS the front end on this path, and that is not a pun: shared_burst::front_end_stage() documents
  // why the family has no enumerator of its own, and the front end is the only caller that asks with it.
  const unsigned family = (which == stage::other) ? ablate_stage_front_end : mask_of_stage(which);
  return mask_covers(ablate_mask_for_cb(cb), family);
}

unsigned shared_burst::ablate_mask_for_cb(id<MTLCommandBuffer> cb)
{
  if (cb == nil) {
    return 0u;
  }
  std::lock_guard<std::mutex> lock(g_ablate_mutex);
  auto it = g_ablate_by_cb.find((__bridge void*)cb);
  return (it != g_ablate_by_cb.end()) ? it->second.mask : 0u;
}

void shared_burst::set_stage(stage which)
{
  burst_state& s  = state();
  s.current_stage = which;
}


id<MTLComputePipelineState> shared_burst::ablation_noop()
{
  return ablation_pipeline_lazy();
}

void shared_burst::forget_ablation(id<MTLCommandBuffer> cb)
{
  forget_ablation_for_cb(cb);
}

void shared_burst::set_commit_label(gpu_lane_probe::stage which)
{
  state().commit_label = which;
}

unsigned shared_burst::size()
{
  return state().n;
}

bool shared_burst::commit()
{
  burst_state& s = state();
  // Hand over the accumulated dispatches FIRST: a stage that encoded nothing per call still has to
  // hand its work over here (there is no later stage to trigger the pipeline change).
  if (s.flush_hook != nullptr) {
    if (!burst_ensure_open(s)) {
      return false;
    }
    shared_burst::flush_hook_t  hook = s.flush_hook;
    void*                       ctx  = s.flush_ctx;
    s.flush_hook                     = nullptr;
    s.flush_ctx                      = nullptr;
    id<MTLComputePipelineState> flushed = hook(ctx, s.enc);
    if (flushed != nil) {
      s.pipeline = flushed;
    }
  }
  if (s.cb == nil) {
    return false;
  }
  id<MTLCommandBuffer>         cb  = s.cb;
  id<MTLComputeCommandEncoder> enc = s.enc;
  s.cb                             = nil;
  s.enc                            = nil;
  s.pipeline                       = nil;
  s.n                              = 0;

  [enc endEncoding];
  d1_trace("commit", cb);
  // The GPU-time probe must be armed before commit (Metal asserts otherwise), and the commit ticket (Q9-F) is
  // taken immediately before it: this buffer can carry the stage fence's wait and the grid-production wait, so
  // the order between its commit and its signaller's is the reading that says whether the wait can resolve.
  // WHICH LABEL: the precedence is written in ONE expression, and that is the point of its shape.
  //
  // The label names what the buffer CARRIES, and Q9-F3's occupancy report reads it against the slots:
  //   * `lane_burst`         - the lane's own burst, the ordinary case;
  //   * `merged_hop`         - the merged route's adopted block, which brings the front end's transforms
  //                            with it, so "the lane's burst" is the WHOLE hop (the distinction the lane
  //                            probe's busy split exists for);
  //   * `merged_hop_ablated` - the ABLATION arm's buffers (OCUDU_LANE_ABLATE), which must be readable on
  //                            their own so an ablated hop never contaminates the delivery numbers
  //                            (dev doc 6.133);
  // most specific wins, i.e. ablated > merged_hop > lane_burst.
  //
  // WHY AN EXPRESSION INSTEAD OF THREE ASSIGNMENTS: the first version assigned them in sequence and the
  // LAST assignment won, so the delivery label silently overwrote the ablation one. That is a bug no
  // compiler and no reviewer caught, and it cost three legs (p80-p82) flown specifically to read samples
  // that were being relabelled out of the report (dev doc 6.137). As nesting, the order is not a sequence
  // that a later edit can append to - it is the value itself.
  const bool ablated = ablation_for_cb(cb, /*create=*/false);
  bool       merged  = false;
#if defined(OCUDU_METAL_STATS)
  merged = (s.commit_label == gpu_lane_probe::stage::merged_hop);
#endif
  const char* burst_label = ablated ? "merged_hop_ablated" : (merged ? "merged_hop" : "lane_burst");
  forget_ablation_for_cb(cb);
  metal::shared_queue::arm_gpu_time(cb, metal::shared_queue::queue_kind::back_end, burst_label);
  metal::shared_queue::note_commit_order(cb);
  // Dev doc 6.95, the tail mark: this is the hop's LAST host act - after it the CPU stands aside (G2). The
  // lane clock turns it into the span from the stage entry that opened this lane, i.e. the CPU's whole
  // participation in the hop (the head of it is handover_us, entry -> extraction commit). It must be taken
  // with the buffer still open and immediately before the commit, so the span covers the encoding too.
  metal::lane_clock.mark_lane_commit();
  // ---- P6.2 (plan doc §11.26): the COMMIT INSTANT, on the grid ------------------------------------------
  // The commit may be handed to the paced commit gate, which issues it at the next grid tick. The ticket
  // above and the landmarks below stay HERE: they are thread_local readings of the committing lane, and moving
  // them would file them under the gate's (empty) lane record. A gate that does not run the task inside its
  // budget returns false, and the buffer is committed right here instead - a commit is never lost, only timed.
  bool committed = false;
  if (ocudu::paced_task_executor* gate = the_commit_gate(); gate != nullptr) {
    committed = gate->execute_and_wait(ocudu::unique_task([cb]() { [cb commit]; }),
                                       std::chrono::microseconds{commit_gate_timeout_us()});
  }
  if (!committed) {
    [cb commit];
  }
  // Dev doc 6.20: if this buffer is a handed-over block (the merged route adopts one), its commit is what a
  // consumer of that grid may order itself against - published here, AFTER the commit.
  shared_burst::note_block_commit_issued(cb);
  burst_stats_commit();
  // The burst is the command buffer whose completion produces the LLRs, i.e. the last one of the
  // lane: registering it here is what lets gpu_lane_probe attribute the residency to the stages that
  // were committed before it on this thread.
  gpu_lane_probe::register_commit(cb, s.commit_label);
  // Consumed: the next burst of this thread is the ordinary one unless it says otherwise again.
  s.commit_label = gpu_lane_probe::stage::equalizer_demapper;
  s.outstanding.push_back(cb);
  return true;
}

bool shared_burst::wait_committed()
{
  burst_state& s = state();
  if (s.outstanding.empty()) {
    return true;
  }
  std::vector<id<MTLCommandBuffer>> outstanding;
  outstanding.swap(s.outstanding);

  bool ok = true;
  for (id<MTLCommandBuffer> cb : outstanding) {
    burst_stats_wait();
    // The completion wait is where the hop's host thread stands still while the device runs, so it is exactly
    // what the site table has to be able to name: `defer_wait`'s ~700 us p50 lives inside this scope.
    ocudu::stall_site_scope waiting("metal.burst_wait");
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
      ocudulog::fetch_basic_logger("PHY").error("Metal burst: command buffer failed with status {}",
                                                static_cast<unsigned long>(cb.status));
      ok = false;
    }
  }
  // Everything the lane holds was committed before this burst on the same queue, so it completed
  // with it: the lane's metrics are final now.
  gpu_lane_probe::close_lane();
  return ok;
}

namespace {

/// A command buffer handed over by an earlier stage and not claimed yet (see shared_burst::deposit_released).
struct handed_entry {
  const void*          grid_base = nullptr;
  /// The RECEIVING SLOT the grid belongs to. Half of the key, and the half that makes it unambiguous: the
  /// grid pool hands a storage address back as soon as the upper PHY drops its reference - i.e. when the
  /// next slot's grid arrives - so a consumer asking one slot late would otherwise be served the NEXT
  /// slot's block, commit and wait for that one, and read a grid nobody ever wrote (measured: 72% of the
  /// PUCCH reports unusable, design document 5.9.15).
  uint64_t             slot      = 0;
  id<MTLCommandBuffer> cb        = nil;
  /// Runs if this entry is dropped instead of claimed (see deposit_released()). Empty when the depositor has
  /// nothing to let go.
  std::function<void()> on_drop;
  /// Grid-production fence generation (see shared_queue::grid_ready_signal), armed by the depositor on the
  /// buffer that will carry the grid: what a HOST reader waits for (ensure_grid_produced()).
  uint64_t generation = 0;
  /// Whether a hop has taken this deposit. An unclaimed one is committed by whoever needs the grid first.
  bool claimed = false;
  /// \brief Whether the command buffer that carries this block's grid-production signal has been COMMITTED.
  ///
  /// Set by the party that commits the block, right after `[cb commit]` (see
  /// shared_burst::note_block_commit_issued()). A device-side wait must not be encoded for a generation whose
  /// carrier is not in the queue yet: Metal releases an unsatisfied wait only after 5.00 s and holds the whole
  /// queue until then (dev doc 6.20, measured offline).
  bool commit_issued = false;
  /// Set by the completion handler. The record outlives the production so that a LATE reader still finds it
  /// and is told "already produced" instead of "unknown" (see ensure_grid_produced()).
  bool produced = false;
  /// \name P0-7: this block's own timeline, on the host's steady clock (see handed_counters).
  ///@{
  std::chrono::steady_clock::time_point deposited_at{};
  /// Deposit -> the moment SOMEONE claimed it (a hop, or the sweep), 0 while unclaimed.
  uint64_t claim_wait_us = 0;
  /// Whether the sweep (not a hop) was the one that claimed it.
  bool swept = false;
  /// Deposit -> completion, 0 while not produced.
  uint64_t produced_wait_us = 0;
  /// \brief The moment the REGISTRY decided to commit this block (Q9-B), or the zero time when it did not.
  ///
  /// The registry commits a block itself in exactly three cases (the sweep, a host reader's fallback, and
  /// the drop of a superseded entry) and hands the commit to the depositor's committer; a block a HOP claimed
  /// is committed by the lane and never passes through here, so this stays zero for it. That is what makes
  /// the pair below readable: a block with a commit time here whose completion was late was late *after* a
  /// commit the registry had already issued - while a block without one waited for its claimer, which is a
  /// different defect.
  std::chrono::steady_clock::time_point commit_issued_at{};
  /// Commit -> completion, in microseconds, 0 while the registry has not committed it or it is not produced.
  uint64_t commit_wait_us = 0;
  ///@}
};

/// Process-wide, because the two ends are two threads: the lower PHY (the radio thread) releases the block
/// its transforms went into, the upper PHY claims it when it starts the hop that reads that grid - or the
/// consumer that reads the grid on the host claims and commits it itself.
struct handed_state {
  std::mutex                   mutex;
  std::deque<handed_entry>     entries; // oldest first
  /// Slot of the newest deposit: the reference the sweep's SLOT window is measured against. Not the entry
  /// point's own slot - a host reader asks about the slot it READS, which can be several slots behind the
  /// receiving chain, and a take asks about the hop's slot, which is one behind by construction.
  uint64_t                     newest_slot = 0;
  shared_burst::handed_counters counters;
};

handed_state& handed()
{
  // Never destroyed on purpose: the report runs from an atexit handler (see burst_stats_report), which runs
  // after the static destructors of this translation unit.
  static handed_state* s = new handed_state();
  return *s;
}

/// \name Q9: the registry's deadline for a block NOBODY claims (dev doc 6.10).
///
/// WHY IT EXISTS AT ALL. A deposit no hop and no host reader ever asks for has no consumer coming, and with the
/// (storage, slot) key it can never be superseded either. It therefore sits in the registry holding the input
/// tokens of its transforms, so the receive buffers those keep alive never come back - which is why the sweep
/// below is what stands between one missed hand-over and a stalled radio. It used to be armed in SLOTS alone,
/// and that is the defect leg `p07-conc2` (2026-09-25) closed: `slot_point::count()` is MODULAR (asserted
/// < nof_slots_per_hyper_system_frame() = 10240 slots = 10.24 s at 15 kHz), so `entry.slot + 2 < slot` is false
/// for every slot in the last two of a hyperframe - and false for EVERY entry right after the counter wraps.
/// The measured waits were exact multiples of 10.24 s (30.72 s = 3.000x), each stuck block held 14 input
/// tokens, the pool went to zero, the receive thread parked in pop_blocking() for 4.998 s and the uplink went
/// silent for the whole park.
///@{

/// \brief How long a deposit may sit unclaimed before the registry commits it itself.
///
/// TIME, not slots, and that is the whole point: a deadline in TIME cannot be defeated by a modular counter,
/// and - see sweep_unclaimed() - it does not need a new deposit to be evaluated. 10 ms is five times the
/// window the slot rule uses (2 slots = 2 ms at 15 kHz) and several times the hop's own deposit -> claim
/// latency, so a block whose consumer is on its way is not reaped early.
constexpr std::chrono::milliseconds sweep_after{10};

/// The receiving chain's own progress, in slots: a block whose slot is this far behind the newest deposit has
/// had its turn - the hop and the host readers of that slot are dispatched within a slot of the symbols being
/// reported, and K = 2 is that window with room to spare.
constexpr uint64_t sweep_after_slots = 2;

/// Why the sweep is due for a block (see sweep_due()).
enum class sweep_reason {
  not_due,       ///< a consumer may still come: leave it alone
  slot_window,   ///< the receiving chain has moved past its slot (the rule that has always run)
  time_deadline  ///< nobody came within sweep_after: the Q9 trigger, and the one the slot rule cannot replace
};

/// \brief Q9: is this block past its window, i.e. must the registry claim and commit it itself?
///
/// TWO triggers, OR'd, evaluated in this order:
///
///  * the SLOT window: the newest deposit is more than `sweep_after_slots` slots past this entry's. The
///    subtraction is guarded by `entry.slot < newest_slot` FIRST, which is what makes it safe across a
///    hyperframe wrap WITHOUT the numerology (which this translation unit deliberately does not have): there,
///    an old entry's slot is LARGER than the new deposit's (10239 against 5), the guard declines, and the
///    block is caught by the time trigger instead - never by a difference that means nothing. Before a wrap
///    this is exactly the rule that has always run (measured on `p07-conc2`: 3700 late commits at concurrency
///    2, i.e. it is the trigger that fires in the healthy case).
///  * the TIME deadline: the deposit is older than `sweep_after` on the host's monotonic clock. This one needs
///    no slot at all, and it is the answer to the half of the defect the slot rule cannot fix: a slot rule only
///    fires when the slot counter moves on, and the pathology is precisely a registry that stops being called.
///
/// \note Called with handed()'s mutex HELD (it reads the entry), and with ONE reading of the clock taken by
///       the caller for the whole pass (see sweep_unclaimed()).
static sweep_reason sweep_due(const handed_entry&                   entry,
                              uint64_t                              newest_slot,
                              std::chrono::steady_clock::time_point now)
{
  if (entry.claimed || entry.produced) {
    return sweep_reason::not_due;
  }
  if ((entry.slot < newest_slot) && ((newest_slot - entry.slot) > sweep_after_slots)) {
    return sweep_reason::slot_window;
  }
  if ((entry.deposited_at != std::chrono::steady_clock::time_point{}) && ((now - entry.deposited_at) > sweep_after)) {
    return sweep_reason::time_deadline;
  }
  return sweep_reason::not_due;
}

/// \brief Q9: claims and collects every block past its window - nobody is coming for it, and its input tokens
///        have to go back.
///
/// ★ IT RUNS AT EVERY ENTRY POINT OF THE REGISTRY (deposit, take, host read), and that is not a detail. The
/// sweep used to live in the deposit path alone, and the pathology it exists for is a registry that STOPS being
/// deposited into: the unclaimed blocks hold their input tokens, the receive pool empties, the receive thread
/// parks in pop_blocking() - and with the radio parked there is no next deposit, so a sweep armed on deposits
/// can never run again. The two threads that DO keep running while the radio is parked (the hop in
/// take_released(), a host reader in claim_grid_production()) are where the way out has to be evaluated.
///
/// The block the CALLER is asking about is claimed by the caller BEFORE this runs: the sweep is for what nobody
/// came for, and it must never be the reason a consumer that DID come is served a miss.
///
/// \param[out] commit_late Receives the blocks this call claimed, in order. The CALLER commits them AFTER
///             unlocking: a commit can run a completion handler (mark_handed_produced()), which takes this
///             same mutex - so committing under the lock would deadlock on it.
/// \return How many blocks were reaped (the caller counts it - Q9-A's `reaped_by_park_blocks`).
static size_t sweep_unclaimed(handed_state& h, std::vector<id<MTLCommandBuffer>>& commit_late)
{
  const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
  size_t                                      reaped = 0;
  for (handed_entry& entry : h.entries) {
    const sweep_reason why = sweep_due(entry, h.newest_slot, now);
    if (why == sweep_reason::not_due) {
      continue;
    }
    // Claimed here so a late hop cannot adopt a buffer that is about to be committed (encoding into a
    // committed buffer is an error): it opens one of its own and reads the grid the sweep writes.
    entry.claimed = true;
    entry.swept   = true;
    // P0-7: the sweep IS the claim here, and the wait it took is the number that says how long this block sat
    // with nobody coming for it (its tokens were held for that whole time).
    if (entry.deposited_at != std::chrono::steady_clock::time_point{}) {
      entry.claim_wait_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                       now - entry.deposited_at)
                                                       .count());
      ++h.counters.claim_count;
      h.counters.claim_wait_sum_us += entry.claim_wait_us;
      h.counters.claim_wait_max_us = std::max(h.counters.claim_wait_max_us, entry.claim_wait_us);
    }
    entry.commit_issued_at = now;
    commit_late.push_back(entry.cb);
    ++h.counters.late_commits;
    ++reaped;
    if (why == sweep_reason::time_deadline) {
      // The subset the SLOT rule could not have caught: on a healthy (unwrapped) leg this stays small, and on
      // the leg that closed Q9 it is what says the time deadline is the rule that got the pool back.
      ++h.counters.late_commits_time;
    }
  }
  return reaped;
}
///@}

/// \brief P0-7: refreshes the "unclaimed and unproduced" gauge from the current entry list.
///
/// Called with handed()'s mutex HELD, at every deposit and every claim: it is the reading that says whether
/// the registry is where the chain parks (see handed_counters::unclaimed_now_max), and it costs one pass over
/// a bounded list per deposit.
static void p0_note_unclaimed_gauge(handed_state& h)
{
  const auto     now = std::chrono::steady_clock::now();
  uint64_t       sitting = 0;
  uint64_t       oldest_us = 0;
  uint64_t       oldest_slot = 0;
  for (const handed_entry& entry : h.entries) {
    if (entry.claimed || entry.produced) {
      continue;
    }
    ++sitting;
    if (entry.deposited_at != std::chrono::steady_clock::time_point{}) {
      const uint64_t age_us =
          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now - entry.deposited_at).count());
      if (age_us > oldest_us) {
        oldest_us   = age_us;
        oldest_slot = entry.slot;
      }
    }
  }
  h.counters.unclaimed_now_max = std::max(h.counters.unclaimed_now_max, sitting);
  if (oldest_us > h.counters.unclaimed_age_max_us) {
    h.counters.unclaimed_age_max_us   = oldest_us;
    h.counters.unclaimed_age_max_slot = oldest_slot;
  }
}

/// \brief P0-7: records that a block reached completion, and keeps the slowest ones for the report.
/// \note Called with handed()'s mutex HELD.
static void p0_note_produced(handed_state& h, const handed_entry& entry)
{
  ++h.counters.produced_count;
  h.counters.produced_wait_sum_us += entry.produced_wait_us;
  h.counters.produced_wait_max_us = std::max(h.counters.produced_wait_max_us, entry.produced_wait_us);
  shared_burst::handed_counters::slow_block* worst = nullptr;
  for (shared_burst::handed_counters::slow_block& candidate : h.counters.slowest) {
    if ((worst == nullptr) || (candidate.produced_wait_us < worst->produced_wait_us)) {
      worst = &candidate;
    }
  }
  if ((worst != nullptr) && (entry.produced_wait_us > worst->produced_wait_us)) {
    worst->slot             = entry.slot;
    worst->claim_wait_us    = entry.claim_wait_us;
    worst->produced_wait_us = entry.produced_wait_us;
    worst->commit_wait_us   = entry.commit_wait_us;
    worst->registry_commit  = entry.commit_issued_at != std::chrono::steady_clock::time_point{};
    worst->claimed          = entry.claimed;
    worst->swept            = entry.swept;
    worst->used             = 1;
  }
}

/// The record of \p grid_base's \p slot, or nullptr.
static handed_entry* find_handed(handed_state& h, const void* grid_base, uint64_t slot)
{
  for (handed_entry& entry : h.entries) {
    if ((entry.grid_base == grid_base) && (entry.slot == slot)) {
      return &entry;
    }
  }
  return nullptr;
}

/// Marks the record of \p cb produced (its grid has been written). Called from the completion handler.
///
/// The record is KEPT: a reader that asks after the production must be able to tell "already written" from
/// "never heard of it", and only the record can say so. The bound evicts old records eventually.
static void mark_handed_produced(id<MTLCommandBuffer> cb)
{
  handed_state&               h = handed();
  std::lock_guard<std::mutex> lock(h.mutex);
  for (handed_entry& entry : h.entries) {
    if (entry.cb == cb) {
      // Q9-E: how long after the GPU finished did THIS HANDLER get to run? The input tokens are released by a
      // completion handler (arm_tokens_on_complete), and so is `produced` below, so a handler dispatched late
      // holds the receive pool exactly as a buffer that RUNS late does - and P0-7 cannot tell the two apart,
      // because it timestamps the handler, not the GPU. `GPUEndTime` is the GPU's own end of this buffer, on
      // the same clock as steady_clock on Darwin (the lane probe differences the two for its queue series), so
      // `now - GPUEndTime` is the time the host spent before it looked. On `p11/p12-conc2` every slow block's
      // `commit->completion` was ~5.00 s while the lane buffers of the same slots took ~7 ms: a lag of ~5 s
      // here means the GPU was DONE and the host was late (handler dispatch), not that the queue was blocked.
      if (cb.GPUEndTime > 0.0) {
        const double now_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const double delay_us = (now_s - cb.GPUEndTime) * 1e6;
        if (delay_us > 0.0) {
          ++h.counters.handler_lag_count;
          h.counters.handler_lag_sum_us += static_cast<uint64_t>(delay_us);
          if (static_cast<uint64_t>(delay_us) > h.counters.handler_lag_max_us) {
            h.counters.handler_lag_max_us   = static_cast<uint64_t>(delay_us);
            h.counters.handler_lag_max_slot = entry.slot;
          }
        }
      }
      entry.produced = true;
      // P0-7: deposit -> completion, the block's own end-to-end wait (its input tokens were held for this long
      // plus the slot's own time before the deposit).
      if (entry.deposited_at != std::chrono::steady_clock::time_point{}) {
        const std::chrono::steady_clock::time_point produced_at = std::chrono::steady_clock::now();
        entry.produced_wait_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(produced_at - entry.deposited_at).count());
        // Q9-B: how much of that wait came AFTER the registry had already committed the block. P0-7 said
        // "claimed in 3 ms, completed in 5.003 s" and could not say which half the 5 s was in; this is the
        // half the registry can see (the lane probe's commit -> completion table is the lane's half).
        if (entry.commit_issued_at != std::chrono::steady_clock::time_point{}) {
          entry.commit_wait_us = static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::microseconds>(produced_at - entry.commit_issued_at).count());
          ++h.counters.commit_count;
          h.counters.commit_wait_sum_us += entry.commit_wait_us;
          h.counters.commit_wait_max_us = std::max(h.counters.commit_wait_max_us, entry.commit_wait_us);
        }
        p0_note_produced(h, entry);
      }
      return;
    }
  }
}

/// \brief Commits a block the registry is about to drop, because nobody ever claimed it.
///
/// A handed-over block is only ever committed by whoever claims it - a hop, or the host reader that needs
/// its grid. When the registry drops one that was never claimed (the storage came back, or the bound was
/// reached), nothing would commit it at all: its dispatches would never run, so its grid would never be
/// written AND the input tokens it carries would never be released. Committing it here costs one late
/// command buffer and removes that whole class of silence.
///
/// The commit itself is the DEPOSITOR's business (the DFT engine knows what a front-end commit owes), so it
/// is installed once through set_drop_committer().
/// Handed to the commit path: the registry has no business knowing what a commit owes, so the caller that
/// deposited the block supplies it (see shared_burst::set_drop_committer()).
static std::atomic<shared_burst::drop_commit_fn>& drop_committer()
{
  static std::atomic<shared_burst::drop_commit_fn> fn{nullptr};
  return fn;
}

static void commit_dropped(id<MTLCommandBuffer> cb)
{
  if (cb == nil) {
    return;
  }
  shared_burst::drop_commit_fn commit = drop_committer().load(std::memory_order_acquire);
  if (commit == nullptr) {
    return;
  }
  commit((__bridge void*)cb);
  // Dev doc 6.20: the block is in the queue now, so a consumer may encode a device-side wait for its
  // generation. Marked AFTER the commit - before it, a consumer could encode its wait and be committed first.
  shared_burst::note_block_commit_issued(cb);
}

} // namespace

void shared_burst::set_drop_committer(drop_commit_fn fn)
{
  drop_committer().store(fn, std::memory_order_release);
}

void shared_burst::note_block_commit_issued(id<MTLCommandBuffer> cb)
{
  if (cb == nil) {
    return;
  }
  handed_state&               h = handed();
  std::lock_guard<std::mutex> lock(h.mutex);
  for (handed_entry& entry : h.entries) {
    if (entry.cb == cb) {
      entry.commit_issued = true;
      return;
    }
  }
  // No entry: the buffer is not a handed-over block (an ordinary burst, a front-end commit, a tool's own
  // command buffer). Not a finding - the mark only exists for the blocks a consumer can be handed.
}

shared_burst::handshake_counters shared_burst::handshake_stats()
{
  handed_state&               h = handed();
  std::lock_guard<std::mutex> lock(h.mutex);
  handshake_counters out;
  out.waits       = h.counters.handshake_waits;
  out.timeouts    = h.counters.handshake_timeouts;
  out.wait_max_us = h.counters.handshake_wait_max_us;
  return out;
}

void shared_burst::deposit_released(const void*          grid_base,
                                    uint64_t             slot,
                                    id<MTLCommandBuffer> cb,
                                    uint64_t             generation,
                                    std::function<void()> on_drop)
{
  if ((grid_base == nullptr) || (cb == nil)) {
    return;
  }
  // ★ THE HANDLER IS ATTACHED HERE, BEFORE THE ENTRY IS PUBLISHED - and the position is load-bearing.
  //
  // Metal REQUIRES a completion handler to be installed BEFORE commit ("Completed handler provided after
  // commit call" is an assertion, not a warning); the two other sites that install one say so in as many
  // words (the gpu time probe in ocudu_metal_queue.mm, and arm_tokens_on_complete() in the DFT engine). This
  // one used to be attached AFTER the locked region, for the good reason that everything which can RUN a
  // handler has to happen outside the lock (mark_handed_produced() takes this same non-recursive mutex). But
  // the entry it belongs to is published into h.entries INSIDE that locked region, and the consumer of a
  // handed buffer runs on ANOTHER THREAD (see the note in release_block: "the adopter commits the buffer").
  // So between the publish and the attach, that thread could take the entry and commit the buffer, and the
  // attach then landed on a committed one. Measured on air, twice: gnb aborted with exactly that assertion,
  // from deposit_released <- dft_metal_engine::release_block <- ofdm_symbol_demodulator_impl::finish_symbol
  // on lower_phy_ul#0 (5.9.69; the report is in ~/Library/Logs/DiagnosticReports).
  //
  // Attaching BEFORE the publish closes that window by construction: while it is being attached the buffer is
  // not yet reachable by anyone, so nobody can commit it in between. It also stays OUTSIDE the lock, which is
  // what keeps the worst case safe rather than fatal - a buffer that had somehow been committed already would
  // run this block inline on THIS thread, where mark_handed_produced() can take the mutex; attaching inside
  // the locked region would deadlock on it instead. Registering a handler and running one are different
  // things, and it was moving both out of the lock that put this one on the wrong side of the commit.
  //
  // The record lives until the buffer COMPLETES: `no record` has to mean `nothing to wait for`, which is what
  // a host reader relies on (ensure_grid_produced()).
  [cb addCompletedHandler:^(id<MTLCommandBuffer> completed) { mark_handed_produced(completed); }];

  // Everything that can run a completion handler or drop a last reference happens OUTSIDE the lock (see the
  // two notes on that below): this function collects what to do and does it at the end.
  std::vector<std::function<void()>> dropped;
  std::vector<id<MTLCommandBuffer>>  commit_late;
  std::vector<id<MTLCommandBuffer>>  released_after_unlock;
  {
    handed_state&               h = handed();
    std::lock_guard<std::mutex> lock(h.mutex);

    handed_entry* entry = find_handed(h, grid_base, slot);
    if (entry != nullptr) {
      // The same (storage, slot) deposited twice: replace. Only the OLD buffer is affected - and if nobody
      // claimed it, it must still be committed (see commit_dropped()).
      if (entry->on_drop) {
        dropped.push_back(std::move(entry->on_drop));
      }
      if (!entry->claimed && !entry->produced) {
        entry->commit_issued_at = std::chrono::steady_clock::now();
        commit_late.push_back(entry->cb);
      }
      released_after_unlock.push_back(entry->cb);
      entry->cb          = cb;
      entry->on_drop     = std::move(on_drop);
      entry->generation  = generation;
      entry->claimed       = false;
      entry->produced      = false;
      entry->commit_issued = false;
      // P0-7: this is a NEW block under the same key, so its timeline starts here (the replaced one never got
      // claimed - that is what `superseded` counts - and its tokens were released by its drop hook).
      entry->deposited_at     = std::chrono::steady_clock::now();
      entry->claim_wait_us    = 0;
      entry->produced_wait_us = 0;
      entry->commit_issued_at = std::chrono::steady_clock::time_point{};
      entry->commit_wait_us   = 0;
      entry->swept            = false;
      ++h.counters.handed;
      ++h.counters.superseded;
    } else {
      handed_entry entry;
      entry.grid_base   = grid_base;
      entry.slot        = slot;
      entry.cb          = cb;
      entry.on_drop     = std::move(on_drop);
      entry.generation  = generation;
      entry.deposited_at = std::chrono::steady_clock::now();
      h.entries.push_back(std::move(entry));
      ++h.counters.handed;
    }
    // Q9: this deposit is the newest slot the sweep's SLOT window is measured against.
    h.newest_slot = slot;
    // P0-7: a new deposit is the instant the "how many blocks are sitting unclaimed" gauge is worth reading
    // again (and the sweep below may claim some of them).
    p0_note_unclaimed_gauge(h);

    // ★ THE ERASE IS THE HOLE, so only PRODUCED entries are erased (5.9.62).
    //
    // "No record" has to mean "nothing to wait for" (see the note at this function's end), and the only way
    // a reader can be left with nothing while the write is still IN FLIGHT is an entry erased before its
    // block completed. This loop used to be able to do exactly that: when no produced entry existed it took
    // the oldest unproduced one, handed it to the late-commit path and erased it in the same breath. Every
    // other removal path keeps the record (supersede replaces the cb inside it, the sweep only sets
    // `claimed`), which is why this was the ONLY way the hole could open.
    //
    // It is now a SOFT bound: while nothing is produced there is nothing safe to reclaim, so the loop stops
    // and lets the completion handlers do it - the sweep commits the unclaimed ones (see below), they
    // complete, `mark_handed_produced` runs, and the next deposit reclaims them. The registry can therefore
    // sit above the bound for as long as a commit is in flight, which is bounded by the sweep window and
    // counted: `evicted_unproduced` is now always 0 by construction (kept, because it is what would say the
    // invariant broke) and `over_bound` says the registry is above the bound with nothing to reclaim - the
    // pressure reading that replaces it.
    while (h.entries.size() > shared_burst::handed_capacity()) {
      size_t victim = SIZE_MAX;
      for (size_t i = 0; i != h.entries.size(); ++i) {
        if (h.entries[i].produced) {
          victim = i;
          break;
        }
      }
      if (victim == SIZE_MAX) {
        ++h.counters.over_bound;
        break;
      }
      if (h.entries[victim].on_drop) {
        dropped.push_back(std::move(h.entries[victim].on_drop));
      }
      released_after_unlock.push_back(h.entries[victim].cb);
      h.entries.erase(h.entries.begin() + static_cast<std::ptrdiff_t>(victim));
      ++h.counters.evicted;
    }

    // ★ NOBODY CLAIMS A SLOT FOREVER. A deposit that no hop and no host reader ever asked for has no
    // consumer coming - and with the (storage, slot) key it can never be superseded either, because that
    // key is never deposited twice. Left alone it sits here holding the input tokens of its transforms, so
    // the receive buffers it keeps alive never come back: measured as handed=64 taken=39 fallback=21 with
    // keepalives=840/896 (four blocks' worth) and the pool at zero, which stalls the radio (5.9.17).
    //
    // The sweep is what reaps those blocks, and since Q9 (§6.10) it is armed on TWO triggers - the receiving
    // chain's own progress in slots, and a 10 ms deadline on the host's monotonic clock - and evaluated at
    // EVERY entry point of the registry rather than on deposits alone (see sweep_unclaimed()).
    (void)sweep_unclaimed(h, commit_late);
  }
  // NOTE: the completion handler was attached at the TOP of this function, BEFORE the entry was published -
  // it cannot be attached here, because by now another thread may already have claimed and committed the
  // buffer (see the note there).

  for (id<MTLCommandBuffer> late : commit_late) {
    commit_dropped(late);
  }
  for (const std::function<void()>& hook : dropped) {
    hook();
  }
  released_after_unlock.clear();
}

id<MTLCommandBuffer> shared_burst::take_released(const void* grid_base, uint64_t slot)
{
  if (grid_base == nullptr) {
    return nil;
  }
  handed_state&                     h    = handed();
  id<MTLCommandBuffer>              taken = nil;
  std::vector<id<MTLCommandBuffer>> commit_late;
  {
    std::lock_guard<std::mutex> lock(h.mutex);
    handed_entry*               entry = find_handed(h, grid_base, slot);
    if ((entry != nullptr) && !entry->claimed) {
      entry->claimed = true;
      ++h.counters.taken;
      // P0-7: how long this block waited for its consumer. A large value here is the hand-over being late, not
      // the GPU being slow - and it is the number the sweep's deadline is measured against.
      if (entry->deposited_at != std::chrono::steady_clock::time_point{}) {
        entry->claim_wait_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                         std::chrono::steady_clock::now() - entry->deposited_at)
                                                         .count());
        ++h.counters.claim_count;
        h.counters.claim_wait_sum_us += entry->claim_wait_us;
        h.counters.claim_wait_max_us = std::max(h.counters.claim_wait_max_us, entry->claim_wait_us);
      }
      taken = entry->cb;
    }
    // ★ Q9: this is one of the two entry points that KEEP RUNNING while the radio is parked, so it is where
    // the sweep has to be evaluated (see sweep_unclaimed()). The block this caller came for was claimed ABOVE,
    // so the sweep can only reap what nobody asked for - a consumer that did come is never served a miss by it.
    (void)sweep_unclaimed(h, commit_late);
  }
  for (id<MTLCommandBuffer> late : commit_late) {
    commit_dropped(late);
  }
  return taken;
}

/// \brief The production promise of (\p grid_base, \p slot): commits it when nobody claimed it, and returns
///        the generation that will mark its completion (0 when there is no record, or none was armed).
///
/// Shared by the two consumers that need it, which differ only in HOW they wait: a host reader blocks on
/// the event (ensure_grid_produced()), a device consumer encodes the wait into its own command buffer
/// (grid_production_generation()). The fallback - a consumer committing a block no hop claimed - is the
/// same debt in both cases, and so is the counter that records it.
///
/// \param[out] to_commit Receives the blocks this call claimed on the caller's behalf - the requested one when
///             nobody had claimed it, plus everything the sweep reaped - in that order. The caller commits
///             them OUTSIDE the lock (a commit can run completion handlers, which take this same lock).
static uint64_t claim_grid_production(handed_state&                      h,
                                      const void*                        grid_base,
                                      uint64_t                           slot,
                                      std::vector<id<MTLCommandBuffer>>& to_commit,
                                      bool*                              must_wait_for_commit = nullptr)
{
  uint64_t      generation = 0;
  handed_entry* entry      = find_handed(h, grid_base, slot);
  if (must_wait_for_commit != nullptr) {
    *must_wait_for_commit = false;
  }
  if (entry == nullptr) {
    // No record at all: either nothing was ever handed over for this (storage, slot) - no hand-over in this
    // build or run - or it was produced long enough ago to be evicted. Counted, because a LATE reader that
    // cannot wait is exactly the case the key was introduced for.
    ++h.counters.grid_not_found;
  } else {
    generation = entry->generation;
    // ★ DEV DOC 6.20: the generation may only be encoded as a DEVICE-side wait once the command buffer that
    // carries the signal has been COMMITTED. Metal holds the whole queue for 5.00 s on an unsatisfied wait and
    // then drops it, so a consumer committed before its producer costs 5 s AND loses the ordering. When the
    // block is claimed but its commit has not been issued yet (the sweep claims under its lock and commits
    // after unlocking; another lane may still be holding the block), the caller waits for that commit - see
    // wait_for_block_commit() - instead of trusting the order.
    if (must_wait_for_commit != nullptr) {
      *must_wait_for_commit = (generation != 0) && entry->claimed && !entry->produced && !entry->commit_issued;
    }
    if (!entry->claimed && !entry->produced) {
      // Nobody will ever commit this one (a slot no hop ran for), and a grid nobody produces is a grid the
      // caller is about to read as garbage: the fallback a hand-over owes. Claimed and collected BEFORE the
      // sweep below, for the same reason as in take_released(): the block the caller asked about is served
      // first, and the sweep is only for what nobody came for.
      entry->claimed          = true;
      entry->commit_issued_at = std::chrono::steady_clock::now();
      to_commit.push_back(entry->cb);
      ++h.counters.fallback_commits;
    }
  }
  // ★ Q9: the host reader is the other entry point that keeps running while the radio is parked - the PUCCH
  // and the SRS read their grids on the HOST thread, which the receive stall never blocks. This is where the
  // pool gets its buffers back when no deposit is coming (see sweep_unclaimed()).
  (void)sweep_unclaimed(h, to_commit);
  return generation;
}

bool shared_burst::ensure_grid_produced(const void* grid_base, uint64_t slot)
{
  if (grid_base == nullptr) {
    return true;
  }
  std::vector<id<MTLCommandBuffer>> to_commit;
  uint64_t                          generation = 0;
  {
    handed_state&               h = handed();
    std::lock_guard<std::mutex> lock(h.mutex);
    generation = claim_grid_production(h, grid_base, slot, to_commit);
  }
  for (id<MTLCommandBuffer> cb : to_commit) {
    // A consumer had to commit it (fallback), or the sweep did: both are counted apart from each other, but
    // the action is the same commit - the first says a host reader found the block nobody claimed, the second
    // that nobody came at all.
    commit_dropped(cb);
  }
  if (generation == 0) {
    return true;
  }
  // Bounded on purpose: a generation nobody signals must not hang the caller for good - and a timeout is
  // counted, because the caller then knows the grid is NOT trustworthy.
  constexpr uint32_t ready_timeout_ms = 200;
  if (!shared_queue::grid_ready_wait(generation, ready_timeout_ms)) {
    handed_state&               h = handed();
    std::lock_guard<std::mutex> lock(h.mutex);
    ++h.counters.ready_timeouts;
    return false;
  }
  return true;
}

/// \brief Dev doc 6.20: waits (bounded) for the command buffer carrying \p grid_base's signal to be committed.
///
/// WHY IT IS NEEDED AT ALL. `grid_production_generation()` hands a consumer the generation of a block that
/// ANOTHER party claimed, and the consumer encodes a device-side wait for it. That wait is only safe - and
/// only cheap - when the carrier is already in the queue: Metal releases an unsatisfied wait after 5.00 s and
/// holds the whole queue until then (measured, wip/metal_wait_timeout_probe.mm), and after the bound the wait
/// is dropped, so the fence stops being a fence.
///
/// HOW LONG IT TAKES. The window it closes is the registry's own "claim under the lock, commit after
/// unlocking" gap (microseconds) or another lane's hop holding the block until it commits (up to that hop's
/// span). The wait is therefore bounded by \p bound and POLLED: the committer needs the registry's mutex to
/// publish the mark, so sleeping while holding it would deadlock.
///
/// \return True when the carrier is committed (or already produced, which the event has reached by then).
static bool wait_for_block_commit(const void* grid_base, uint64_t slot, std::chrono::microseconds bound)
{
  handed_state&     h        = handed();
  const auto        deadline = std::chrono::steady_clock::now() + bound;
  const auto        started  = std::chrono::steady_clock::now();
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(h.mutex);
      handed_entry*               entry = find_handed(h, grid_base, slot);
      if ((entry == nullptr) || entry->commit_issued || entry->produced) {
        const uint64_t waited_us =
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() -
                                                                                        started)
                                      .count());
        ++h.counters.handshake_waits;
        h.counters.handshake_wait_max_us = std::max(h.counters.handshake_wait_max_us, waited_us);
        return true;
      }
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(20));
  }
}

uint64_t shared_burst::grid_production_generation(const void* grid_base, uint64_t slot)
{
  if (grid_base == nullptr) {
    return 0;
  }
  // How long a consumer may wait for the carrier's commit before it gives up on the DEVICE ordering. The
  // window it closes is microseconds wide (the registry's claim->commit gap); a claiming hop's own span is
  // the long tail, and the waiter would have to wait for that block's COMPLETION anyway.
  constexpr std::chrono::microseconds commit_handshake_bound{2000};

  std::vector<id<MTLCommandBuffer>> to_commit;
  uint64_t                          generation           = 0;
  bool                              must_wait_for_commit = false;
  {
    handed_state&               h = handed();
    std::lock_guard<std::mutex> lock(h.mutex);
    generation = claim_grid_production(h, grid_base, slot, to_commit, &must_wait_for_commit);
  }
  for (id<MTLCommandBuffer> cb : to_commit) {
    commit_dropped(cb);
  }
  if (must_wait_for_commit && !wait_for_block_commit(grid_base, slot, commit_handshake_bound)) {
    // ★ The carrier's commit did not come: DO NOT hand the generation out (a device-side wait for it can cost
    // 5 s and is dropped after that), and order the consumer on the HOST instead - the pre-5.9.23 behaviour,
    // bounded at 200 ms and counted, and correct: the grid the caller is about to read really is produced by
    // that block. This must stay at 0; a non-zero value is a leg whose consumers had to be ordered on the host.
    {
      handed_state&               h = handed();
      std::lock_guard<std::mutex> lock(h.mutex);
      ++h.counters.handshake_timeouts;
    }
    // Order the consumer on the HOST instead - the pre-5.9.23 behaviour, bounded at 200 ms and counted by
    // ready_timeouts. It is the correct wait (the grid the caller is about to read really is produced by that
    // block); what it costs is a blocked consumer, which is strictly better than a queue held for 5 s.
    (void)ensure_grid_produced(grid_base, slot);
    return 0;
  }
  // The caller may also learn here that the block was already produced: the generation it gets then names a
  // value the event has reached, and encoding the wait on it is a satisfied wait rather than a mistake.
  return generation;
}

void shared_burst::reap_unclaimed_now(handover_reap_hook::reap_reason why)
{
  std::vector<id<MTLCommandBuffer>> commit_late;
  {
    handed_state&               h = handed();
    std::lock_guard<std::mutex> lock(h.mutex);
    // Counted BEFORE the sweep, so a leg can tell "a dry pool asked, and there was nothing to reap" (the
    // holder is then a CLAIMED block, which the sweep must not touch) from "a dry pool never asked at all" -
    // and, since dev doc 6.34, the same pair for the ORDINARY take, which is the entry point a quiet window
    // needs (see handover_reap_hook).
    const uint64_t reaped  = sweep_unclaimed(h, commit_late);
    const bool     by_take = (why == handover_reap_hook::reap_reason::take);
    if (by_take) {
      ++h.counters.reaped_by_take_events;
      h.counters.reaped_by_take_blocks += reaped;
    } else {
      ++h.counters.reaped_by_park_events;
      h.counters.reaped_by_park_blocks += reaped;
    }
  }
  for (id<MTLCommandBuffer> late : commit_late) {
    commit_dropped(late);
  }
}

void shared_burst::set_stage_wait(uint64_t generation)
{
  state().stage_wait = generation;
}

bool shared_burst::stage_wait_pending()
{
  return state().stage_wait != 0;
}

void shared_burst::set_grid_wait(uint64_t generation)
{
  state().grid_wait = generation;
}

bool shared_burst::grid_wait_pending()
{
  return state().grid_wait != 0;
}

shared_burst::handed_counters shared_burst::handed_stats()
{
  handed_state&               h = handed();
  std::lock_guard<std::mutex> lock(h.mutex);
  handed_counters out   = h.counters;
  for (const handed_entry& entry : h.entries) {
    out.unproduced += entry.produced ? 0u : 1u;
  }
  return out;
}

void shared_burst::set_flush_hook(void* context, flush_hook_t hook)
{
  burst_state& s = state();
  if ((s.flush_hook != nullptr) && ((s.flush_hook != hook) || (s.flush_ctx != context))) {
    // A different stage took over the registration: hand its pending work over before it can be
    // lost (the encoder may still be nil when nothing was encoded yet, which the hook tolerates).
    (void)shared_burst::flush_pending();
  }
  s.flush_ctx  = context;
  s.flush_hook = hook;
}

void* shared_burst::flush_hook_context()
{
  return state().flush_ctx;
}

id<MTLComputePipelineState> shared_burst::flush_pending()
{
  burst_state& s = state();
  if (s.flush_hook == nullptr) {
    return nil;
  }
  flush_hook_t                hook = s.flush_hook;
  void*                       ctx  = s.flush_ctx;
  s.flush_hook                     = nullptr;
  s.flush_ctx                      = nullptr;
  id<MTLComputePipelineState> flushed = hook(ctx, s.enc);
  if (flushed != nil) {
    // The dispatches stay in the burst and the stage tracking keeps their pipeline, so the barrier
    // of the next stage still lands after them.
    s.pipeline = flushed;
  }
  return flushed;
}

void shared_burst::count_dispatch(stage which)
{
  // The OPEN burst's own count: size() is what a stage - and the estimator's unit test - reads to check
  // that its dispatches really went into the shared command buffer instead of one of its own. Only the
  // open burst is counted: a dispatch of a stage that runs on its own command buffer is not part of any
  // lane, and burst_ensure_open() resets the count when the next burst opens anyway.
  burst_state& bs = state();
  if (bs.cb != nil) {
    ++bs.n;
    // B' (2026-10-07): the command-buffer-split arm, hung HERE because this is the one site every dispatch of
    // the lane already passes through - so the burst's own progress is exact and the arm costs one comparison
    // when it is off. See lane_split_cb_maybe() for why the boundary is what is left to measure.
    lane_split_cb_maybe(bs);
  }
  // Q9-F5 (dev doc 6.162): the family name follows the dispatch, for the DEFERRED routes. A stage that
  // accumulates its dispatches hands them over later, through the flush hook, and the binding decision for
  // them happens there - where the only thing that still remembers which family they belong to is this field.
  // It is also why the field is refreshed here and not only by set_stage(): the count call is the one site
  // every dispatch already has. (`other` deliberately does not clear it: the estimator's own bookkeeping
  // calls do not name a family, and clearing would erase the family the next deferred binding needs.)
  if (which != stage::other) {
    bs.current_stage = which;
  }
  // Q9-F5 (dev doc 6.163): the coverage counter counts DISPATCHES, and it takes the ablation decision HERE,
  // where both halves of the question are finally available at once - the burst's own mask, and the family
  // this dispatch belongs to (which is this call's argument on every route).
  //
  // WHY THE DECISION CANNOT BE TAKEN EARLIER, which is what three implementations got wrong. A stage names
  // itself with set_stage() BEFORE it opens its encoder, and on the deferred routes the burst is not even
  // OPEN at that moment (`s.cb == nil`, measured on the offline chain: every `set_stage(demapper)` of the
  // deferred path ran with a nil buffer, so the decision it computed was "no arm"), while the dispatches
  // themselves are encoded much later, from the flush hook, into the burst the NEXT stage opened. The mask
  // lives on the buffer; the family lives on the call; only here are the two in the same place. The five legs
  // p133-p137 are the record of what a counter that guessed instead measured.
  if ((bs.cb != nil) && (which != stage::other)) {
    const unsigned family = mask_of_stage(which);
    const bool     on     = ablation_for_cb(bs.cb, /*create=*/true);
    ablate_coverage().count_bind(family, on && mask_covers(ablate_mask_for_cb(bs.cb), family));
  }
#if defined(OCUDU_METAL_STATS)
  burst_stats_t& s = stats();
  s.dispatches.fetch_add(1, std::memory_order_relaxed);
  switch (which) {
    case stage::equalizer:
      s.eq_dispatches.fetch_add(1, std::memory_order_relaxed);
      break;
    case stage::demapper:
      s.demap_dispatches.fetch_add(1, std::memory_order_relaxed);
      break;
    case stage::channel_estimator:
      s.ce_dispatches.fetch_add(1, std::memory_order_relaxed);
      break;
    case stage::other:
      break;
  }
#else
  (void)which;
#endif
}

} // namespace metal
} // namespace ocudu
