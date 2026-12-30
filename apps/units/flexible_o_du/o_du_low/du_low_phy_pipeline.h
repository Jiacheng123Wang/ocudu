// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#pragma once

#include "ocudu/phy/phy_pipeline_mode.h"
#include "ocudu/support/error_handling.h"
#include <optional>
#include <string>
#include <string_view>

namespace ocudu {

/// Expert-phy backend knobs that take part in the uplink pipeline orchestration, plus the pipeline mode itself.
///
/// All of them carry their raw command-line values, "auto" included: "auto" is only resolved here.
struct phy_pipeline_request {
  /// `expert_phy --phy_pipeline`: "auto" (derive the mode from the module knobs), "cpu", "cpu_gpu" or "gpu".
  std::string mode = "auto";
  /// `expert_phy --pusch_dft_type`.
  std::string dft = "auto";
  /// `expert_phy --pusch_channel_estimator_algo`.
  std::string ch_est = "auto";
  /// `expert_phy --pusch_channel_equalizer_backend`.
  std::string equalizer = "auto";
  /// `expert_phy --pusch_ldpc_decoder_type`.
  std::string ldpc = "auto";
  /// `expert_phy --device_resource_grid`: "auto" (follow the pipeline mode), "on" or "off".
  std::string device_grid = "auto";
  /// `expert_phy --pusch_receiver_backend`: "auto" (the mode's classic receiver), "classic" or "ai".
  std::string receiver = "auto";
  /// `expert_phy --pusch_receiver_model`: the compiled model the ai receiver binds. Empty means "none was given",
  /// which is a conflict rather than a run that quietly computes the classical result (see resolve_phy_pipeline).
  std::string receiver_model;
};

/// Which offload backends are linked into this binary (from the ENABLE_METAL_* build options).
struct phy_backend_availability {
  bool dft       = false;
  bool ch_est    = false;
  bool equalizer = false;
  bool demapper  = false;
  bool ldpc      = false;
  /// Whether the AI depth-3 receiver can COMPUTE in this binary: the Metal receive stack it runs on is built, so a
  /// command line that asks for it gets the network rather than a substitution. It is a build capability like the
  /// four Metal flags above, and it became true on 2026-10-16 - before that the resolver substituted the classic
  /// receiver for every "ai" request and said so (stage 1, see the STAGE 1 note in du_low_config.h). What is NOT
  /// settled by this flag is whether a model bound at run time: an "ai" run with no model, or with one that failed
  /// to load, reports that its output is the CLASSICAL result (pusch_depth3_receiver::is_identity).
  bool ai_receiver = false;
};

/// \brief Whether a resolved "ai" receiver value is bound to an actual backend yet.
///
/// STAGE S-1 returns TRUE, and the meaning is narrower than it sounds. The AI arm's HEAD now exists as a real
/// object on its own call path (see pusch_depth3_receiver.h), so a command line asking for "ai" gets an arm rather
/// than a substitution -- but that head forwards to the classical estimator and demodulator, so its output is
/// bit-identical to "classic" and is NOT an AI result. The distinction this function used to carry has therefore
/// MOVED rather than disappeared: it is no longer "was the request honoured", it is "did anything compute".
/// \ref pusch_depth3_receiver::is_identity answers the second, and the PUSCH factory prints it at construction.
/// A consumer that reports "the AI receiver ran" must consult that, not this.
constexpr bool ai_receiver_bound()
{
  return true;
}

/// Availability of the offload backends in this binary.
///
/// \note Deliberately not inline: the value comes from build-time definitions that only this component's translation
/// units carry, so every TU must link the very same definition (see du_low_phy_pipeline.cpp) instead of compiling its
/// own copy - callers outside this component (e.g. the flexible O-DU factory, which resolves the DFT backend for the
/// lower PHY) would otherwise silently take an all-unavailable copy.
phy_backend_availability query_phy_backend_availability();

/// \brief The model the ai receiver binds when --pusch_receiver_model is not given.
///
/// A build-time constant (CMake OCUDU_DEPTH3_DEFAULT_MODEL, which since 2026-11-29 points at
/// `ai_assets/depth3_ceb36_e120d_1128`: the modulation-conditioned 36-block bundle that leads the workflow's ruler with
/// 11 983 424 delivered bits, +3.61 % over the classical chain). It lives in one translation unit and not in a macro
/// every TU could see for the same reason
/// \ref query_phy_backend_availability does: a header-level default would let two consumers disagree about which
/// model a run without the knob binds, and the run's own log would be the only place to notice.
///
/// Empty means this build carries no default, and an "ai" request without a model is then a conflict.
std::string_view default_depth3_model_path();

/// Effective configuration of the uplink pipeline: one backend per module, all "auto" resolved.
struct phy_pipeline_effective {
  /// Effective mode (never "auto").
  phy_pipeline_mode mode = phy_pipeline_mode::cpu;
  /// Effective DFT backend: "cpu" or "metal".
  std::string dft = "cpu";
  /// Effective channel estimator backend: "cpu", "metal_mmse", "metal_nn_mmse" or "helena".
  std::string ch_est = "cpu";
  /// Effective channel equalizer backend: "cpu" or "metal".
  std::string equalizer = "cpu";
  /// Effective LDPC decoder backend (the LDPC decoder is not part of the fused lane).
  std::string ldpc = "auto";
  /// True when the mode runs the IQ -> LLR chain as one fused device-side lane.
  bool lane_fused = false;
  /// Keep the resource grid on the device: the OFDM demodulation writes it from the GPU (see
  /// ofdm_demodulator_configuration::device_grid_write) and the CPU reads the same memory.
  bool device_grid = false;
  /// \brief The frequency-domain grid of the fused lane is produced by the HOST (a CPU DFT), not by the
  ///        device's OFDM demodulation.
  ///
  /// WHY IT EXISTS (dev doc 6.205-6.207). The fused lane's front end normally runs the slot's transforms on
  /// the device and hands its command buffer over to the lane (D1), so the grid is written by the GPU. With
  /// a CPU DFT the transforms run in the RECEIVE THREAD while it is blocked waiting for the slot's samples
  /// anyway - the front end's own work then leaves the hop's critical path - and the grid is written from
  /// the host into the SAME device-visible storage, so the estimator, the equalizer and the demapper keep
  /// reading it on the device. It is a measurement arm: it costs the device grid write and the one
  /// host->device data dependency the fused lane otherwise does not have, and it is OFF unless
  /// `--pusch_dft_type cpu` asks for it (see the `gpu` case of resolve_phy_pipeline()).
  bool host_grid = false;
  /// \brief Which receiver computes the depth-3 unit: "classic" or "ai" (never "auto").
  ///
  /// STAGE 1: \c ai is carried and reported, but every consumer still builds the classic receiver - see
  /// \ref ai_receiver_bound(). The value therefore changes NOTHING measurable yet, which is the point: the knob
  /// is proven inert before a backend is wired to it.
  std::string receiver = "classic";
  /// \brief The compiled model the ai receiver binds: the requested one, or the build's default when none was given.
  ///
  /// Resolved here rather than in the factory so that ONE value describes the run: the validator checks that it
  /// exists, the translator hands it to the PUSCH factory and logs it, and the arm reports it in its banner. Empty
  /// only when the request asked for no model AND this build carries no default - which is a conflict, because the
  /// arm would then be the identity while the run says "ai".
  std::string receiver_model;
};

/// Whether a per-module backend value runs on the CPU.
///
/// "auto" counts as CPU: outside the fused lane it selects the CPU implementation, which is the historical default of
/// every one of these knobs. The LDPC-specific CPU flavors ("generic", "neon", "avx2", "avx512") are CPU as well;
/// everything else ("metal", "metal_*", "helena") offloads.
inline bool is_cpu_phy_backend(std::string_view value)
{
  return (value == "auto") || (value == "cpu") || (value == "generic") || (value == "neon") || (value == "avx2") ||
         (value == "avx512");
}

/// Per-module backend substitutions applied when the fused lane takes a module over.
namespace phy_pipeline_lane_defaults {
/// \brief DFT backend of the fused lane: the CPU one, so the frequency-domain grid is written by the HOST.
///
/// FLIPPED 2026-09-30 (dev doc 6.212/6.215). The lane used to take the DFT onto the device like the other
/// three modules; the measurement arms showed that keeping it on the HOST is worth **~118 us per hop**
/// (three back-to-back pairs, the control legs reproducing to 3 us), because:
///  * the receive thread is blocked waiting for the slot's samples anyway, and the per-symbol transform of a
///    768-point FFT costs 2.88 us against a 35.7 us symbol period (vDSP does it in 1.54 us);
///  * with the DFT on the device, the front end's command buffers share the LANE's queue - the engine picks
///    one queue per instance and the block hand-over puts it on the back-end one - and the lane pays
///    ~112-115 us of queue wait for them (dev doc 6.209/6.212).
/// The grid stays in device-visible storage either way, so the estimator, the equalizer and the demapper are
/// untouched: only its WRITER changes. The Metal DFT is still available and is asked for explicitly with
/// `--pusch_dft_type metal` (or its alias `gpu`), which is the historical configuration.
constexpr const char* dft = "cpu";
/// Channel estimator backend of the fused lane.
constexpr const char* ch_est = "metal_mmse";
/// Channel equalizer backend of the fused lane.
constexpr const char* equalizer = "metal";
} // namespace phy_pipeline_lane_defaults

/// Appends a "option conflicts with the mode" message to \c error.
inline void
set_phy_pipeline_conflict(std::string& error, phy_pipeline_mode mode, std::string_view option, std::string_view value)
{
  error = "--phy_pipeline " + std::string(to_string(mode)) + " conflicts with " + std::string(option) + " " +
          std::string(value);
  if (mode == phy_pipeline_mode::cpu) {
    error += ": the CPU pipeline requires a CPU backend for every module (use --phy_pipeline cpu_gpu to offload "
             "individual modules)";
  } else if (mode == phy_pipeline_mode::npu) {
    error += ": the npu mode runs every PHY module on the CPU/DSP (only the learned depth-3 receiver runs on the "
             "ANE), so the module backend knobs must stay at auto/cpu";
  } else {
    error += ": the fused lane runs the whole chain on the device, so the backend of every module it owns is the "
             "lane's own (leave the knob at its default \"auto\"); the module knobs only choose backends in "
             "--phy_pipeline cpu_gpu";
  }
}

/// \brief Resolves the effective uplink pipeline configuration from the expert-phy knobs.
///
/// The five per-module knobs (DFT, channel estimator, equalizer, LDPC decoder, device resource grid)
/// are the module-level offload selection of \c cpu_gpu: they choose, module by module, what runs on
/// the CPU and what runs on the device. \c cpu forbids every offload (any knob that selects one is a
/// conflict) and \c gpu takes the whole set over (a knob may only repeat the lane's own backend, and
/// --phy_pipeline gpu alone selects the same configuration as the five knobs spelled out - see
/// du_low_phy_pipeline_test).
///
/// Three rules, one per mode (see phy_pipeline_mode):
/// - \c cpu: every module knob must be a CPU backend, otherwise it is a configuration conflict. "auto" resolves to
///   "cpu".
/// - \c cpu_gpu: the knobs are honored as configured; "auto" resolves to "cpu".
/// - \c gpu: the fused lane takes over the DFT, the channel estimator, the equalizer and the demapper. Their knobs
///   must be left at "auto" (an explicit CPU backend is a conflict: this mode has no CPU fallback); "auto" resolves
///   to the lane's own backend. The LDPC decoder is not part of the lane, so its knob keeps its meaning in every
///   mode -- the LLR still leaves the device for the CPU decoder.
///
/// A backend that is not built into this binary (ENABLE_METAL_* off) falls back to its CPU implementation, which is
/// the same policy the PHY factories apply at construction time; the caller logs the substitution as part of the
/// effective configuration.
///
/// \param[in]  request   Raw expert-phy knobs.
/// \param[in]  available Offload backends built into this binary.
/// \param[out] error     Human-readable reason when the function returns an empty optional.
/// \return The effective configuration, or an empty optional on a configuration conflict.
inline std::optional<phy_pipeline_effective>
resolve_phy_pipeline(const phy_pipeline_request&     request,
                     const phy_backend_availability& available,
                     std::string&                    error,
                     std::string_view                default_model = default_depth3_model_path())
{
  phy_pipeline_effective out;
  out.dft       = request.dft;
  out.ch_est    = request.ch_est;
  out.equalizer = request.equalizer;
  out.ldpc      = request.ldpc;

  // Effective mode: an unspecified mode follows the module knobs, so that a command line without --phy_pipeline keeps
  // behaving exactly as it did before the mode existed.
  if (request.mode == "auto") {
    const bool offload = !is_cpu_phy_backend(request.dft) || !is_cpu_phy_backend(request.ch_est) ||
                         !is_cpu_phy_backend(request.equalizer) || !is_cpu_phy_backend(request.ldpc);
    out.mode = offload ? phy_pipeline_mode::cpu_gpu : phy_pipeline_mode::cpu;
  } else if (!phy_pipeline_mode_from_string(request.mode, out.mode)) {
    error = "Invalid UL PHY pipeline mode '" + request.mode + "'. Accepted values [auto,cpu,cpu_gpu,gpu,npu]";
    return std::nullopt;
  }

  // Device resource grid: "auto" follows the mode (the fused lane owns the grid, the module-level offload keeps the
  // host one, so a command line without this knob behaves exactly as before the capability existed).
  if (request.device_grid == "auto") {
    out.device_grid = (out.mode == phy_pipeline_mode::gpu);
  } else if (request.device_grid == "on") {
    out.device_grid = true;
  } else if (request.device_grid == "off") {
    out.device_grid = false;
  } else {
    error = "Invalid device resource grid value '" + request.device_grid + "'. Accepted values [auto,on,off]";
    return std::nullopt;
  }

  // Depth-3 receiver: "auto" is the mode's classic receiver, so a command line without this knob behaves exactly
  // as before the capability existed. The AI receiver runs on the device, which two of the three modes cannot
  // express - and both are CONFLICTS rather than silent overrides (see the header of pusch_receiver_backend):
  //   * cpu forbids every offload, so an AI receiver there is the same conflict as a Metal DFT;
  //   * cpu_gpu is per-MODULE offload and cannot say "these three modules at once", so accepting it would leave
  //     the mode unable to describe what it runs.
  // `npu` IMPLIES THE NETWORK (2026-11-05, user ruling). The mode means "the whole PHY on the CPU and the network on
  // the ANE", so asking for it and then not running the network would leave it indistinguishable from `cpu` -- and a
  // mode whose name promises a receiver the run does not use is the failure this matrix exists to refuse. An explicit
  // `classic` alongside `npu` is therefore a conflict rather than an override.
  if (request.receiver == "auto") {
    out.receiver = (out.mode == phy_pipeline_mode::npu) ? "ai" : "classic";
  } else if (request.receiver == "classic") {
    if (out.mode == phy_pipeline_mode::npu) {
      error = "--phy_pipeline npu with --pusch_receiver_backend classic: npu means the PHY on the CPU and the "
              "network on the ANE, so without the network it is exactly --phy_pipeline cpu. Drop the mode or ask for "
              "the ai receiver.";
      return std::nullopt;
    }
    out.receiver = "classic";
  } else if (request.receiver == "ai") {
    if (out.mode == phy_pipeline_mode::cpu) {
      set_phy_pipeline_conflict(error, out.mode, "--pusch_receiver_backend", request.receiver);
      return std::nullopt;
    }
    if (out.mode == phy_pipeline_mode::cpu_gpu) {
      error = "--phy_pipeline cpu_gpu conflicts with --pusch_receiver_backend ai: the AI receiver replaces the "
              "channel estimator, the equalizer and the demapper together (depth 3 is one unit), which per-module "
              "offload cannot express - use --phy_pipeline npu";
      return std::nullopt;
    }
    if (out.mode == phy_pipeline_mode::gpu) {
      error = "--phy_pipeline gpu with --pusch_receiver_backend ai was retired (2026-11-05): it measured the arm "
              "against the GPU lane's classical chain rather than the CPU one. Use --phy_pipeline npu.";
      return std::nullopt;
    }
    out.receiver = "ai";
  } else {
    error = "Invalid PUSCH receiver backend value '" + request.receiver + "'. Accepted values [auto,classic,ai]";
    return std::nullopt;
  }

  // A model is what makes the arm COMPUTE, so every path that ends at the AI receiver resolves one: the requested
  // model, or the one this build carries as its default (E4, see default_depth3_model_path). The distinction matters
  // because the failure this matrix exists to refuse is a run that REPORTS "ai" while the classical chain produces
  // its output -- which is what an arm without a model is (it forwards), and which cost a flight before the
  // capability was wired. This sits AFTER the branch above so that `npu` -- which implies the receiver without
  // naming it -- gets the default too; keeping it inside the `ai` branch is what made the first npu flight refuse a
  // model the build carries.
  if (out.receiver == "ai") {
    out.receiver_model = request.receiver_model.empty() ? std::string(default_model) : request.receiver_model;
    if (out.receiver_model.empty()) {
      error = "--pusch_receiver_backend ai needs a model and this build carries no default one: pass "
              "--pusch_receiver_model <model.mlmodelc>. Without a model the AI arm is the identity, so the run "
              "would report receiver=ai while the CLASSICAL chain produced its output";
      return std::nullopt;
    }
  }

  switch (out.mode) {
    case phy_pipeline_mode::cpu:
    // `npu` takes the SAME MODULE MATRIX as `cpu` (2026-11-05): every PHY module is on the host, for the same
    // reason -- the air chain's classical receiver is the CPU one, and an AI arm measured inside the GPU lane was
    // compared against a different chain. What differs is only that the learned receiver is allowed here and
    // refused in `cpu`, and that nothing may write the grid on the device. `lane_fused` therefore stays false:
    // there is no single-submission lane in this mode.
    case phy_pipeline_mode::npu:
      // No module may offload in this mode: report the first conflict instead of silently running on the CPU.
      if (!is_cpu_phy_backend(request.dft)) {
        set_phy_pipeline_conflict(error, out.mode, "--pusch_dft_type", request.dft);
        return std::nullopt;
      }
      if (!is_cpu_phy_backend(request.ch_est)) {
        set_phy_pipeline_conflict(error, out.mode, "--pusch_channel_estimator_algo", request.ch_est);
        return std::nullopt;
      }
      if (!is_cpu_phy_backend(request.equalizer)) {
        set_phy_pipeline_conflict(error, out.mode, "--pusch_channel_equalizer_backend", request.equalizer);
        return std::nullopt;
      }
      if (!is_cpu_phy_backend(request.ldpc)) {
        set_phy_pipeline_conflict(error, out.mode, "--pusch_ldpc_decoder_type", request.ldpc);
        return std::nullopt;
      }
      // Writing the grid from the device is an offload of the OFDM demodulation, which this mode does not allow.
      if (request.device_grid == "on") {
        set_phy_pipeline_conflict(error, out.mode, "--device_resource_grid", request.device_grid);
        return std::nullopt;
      }
      // Keep the requested CPU flavor of the LDPC decoder (e.g. a specific SIMD implementation).
      out.dft       = "cpu";
      out.ch_est    = "cpu";
      out.equalizer = "cpu";
      break;

    case phy_pipeline_mode::cpu_gpu:
      if (request.dft == "auto") {
        out.dft = "cpu";
      }
      if (request.ch_est == "auto") {
        out.ch_est = "cpu";
      }
      if (request.equalizer == "auto") {
        out.equalizer = "cpu";
      }
      break;

    case phy_pipeline_mode::gpu:
      // The lane owns the estimator and the equalizer: a knob that selects the CPU cannot be honored - the mode
      // has no CPU fallback - so it is a conflict rather than a silent override. Any other value stands: the
      // knobs keep picking the FLAVOR of a device backend (a different Metal estimator, say), which is what
      // they are for in cpu_gpu; what they may not do is claim the module runs on the CPU while the lane runs
      // it on the device.
      //
      // THE DFT IS NOT ONE OF THEM ANY MORE (flipped 2026-09-30, dev doc 6.215). Its DEFAULT in this mode is
      // the CPU (see phy_pipeline_lane_defaults::dft): the grid is written by the HOST and the lane keeps the
      // estimator, the equalizer and the demapper on the device. The Metal DFT - the historical configuration
      // - is asked for explicitly, with `--pusch_dft_type metal` or its alias `gpu`; the alias is normalized
      // to the canonical value here so that every consumer downstream (the lower PHY's DFT factory, the
      // effective-configuration log) sees one spelling. Either way the grid stays in device-visible storage
      // (device_grid below) and the three consumers are untouched: only the grid's WRITER changes.
      if (is_cpu_phy_backend(request.ch_est) && (request.ch_est != "auto")) {
        set_phy_pipeline_conflict(error, out.mode, "--pusch_channel_estimator_algo", request.ch_est);
        return std::nullopt;
      }
      if (is_cpu_phy_backend(request.equalizer) && (request.equalizer != "auto")) {
        set_phy_pipeline_conflict(error, out.mode, "--pusch_channel_equalizer_backend", request.equalizer);
        return std::nullopt;
      }
      out.dft = (request.dft == "auto") ? phy_pipeline_lane_defaults::dft : request.dft;
      if (out.dft == "gpu") {
        out.dft = "metal"; // the alias of the device DFT
      }
      out.ch_est     = (request.ch_est == "auto") ? phy_pipeline_lane_defaults::ch_est : request.ch_est;
      out.equalizer  = (request.equalizer == "auto") ? phy_pipeline_lane_defaults::equalizer : request.equalizer;
      out.lane_fused = true;
      break;
  }

  // A receiver the binary does not carry falls back to the classic one, exactly like a missing device backend falls
  // back to its CPU implementation above - the difference being that this substitution MUST be visible, because the
  // command line asked for a different receiver and would otherwise get the classic chain under a name that promises
  // another one. Since 2026-10-16 the capability is real (OCUDU_DEPTH3_AI_AVAILABLE, the Metal receive stack), so
  // this path is taken only by a binary built without it - and there the substitution is exactly right.
  if ((out.receiver == "ai") && (!available.ai_receiver || !ai_receiver_bound())) {
    out.receiver = "classic";
  }

  // A backend that is not linked into this binary falls back to the CPU implementation (or, for the LDPC decoder, to
  // the CPU-selecting "auto") instead of failing the whole application. The caller reports the substitution.
  if (!available.dft && !is_cpu_phy_backend(out.dft)) {
    out.dft = "cpu";
  }
  if (!available.ch_est && !is_cpu_phy_backend(out.ch_est)) {
    out.ch_est = "cpu";
  }
  if (!available.equalizer && !is_cpu_phy_backend(out.equalizer)) {
    out.equalizer = "cpu";
  }
  if (!available.ldpc && !is_cpu_phy_backend(out.ldpc)) {
    out.ldpc = "auto";
  }

  // Read AFTER the substitutions above: a DFT that ended up on the CPU for any reason - asked for, or
  // forced by a binary without the Metal one - is what makes the grid a host-written buffer.
  out.host_grid = is_cpu_phy_backend(out.dft);

  return out;
}

/// Checks the prerequisites of the fused lane: the offload backends it is built from must be linked in.
/// \param[in] available   The device backends built into this binary.
/// \param[in] dft_on_cpu  Whether the lane's DFT was asked to run on the CPU - the host-grid arm, see
///                        phy_pipeline_effective::host_grid. The Metal DFT is then NOT required (nothing on
///                        the device writes the grid), while the three device-side consumers still are.
/// \return An empty string when the lane can run, the reason otherwise.
inline std::string check_phy_pipeline_lane_available(const phy_backend_availability& available, bool dft_on_cpu = false)
{
  if ((dft_on_cpu || available.dft) && available.ch_est && available.equalizer && available.demapper) {
    return {};
  }
  return std::string("the fused UL PHY pipeline (--phy_pipeline gpu) requires the ") +
         (dft_on_cpu ? "Metal channel estimator, equalizer and soft demapper"
                     : "Metal DFT, channel estimator, equalizer and soft demapper") +
         " backends, which are not built into this binary";
}

/// \brief Resolves the effective configuration from the expert-phy knobs, aborting on a configuration conflict.
///
/// The configuration validator rejects conflicts before any factory is built; reaching this point with one means the
/// two paths disagree, so fail loudly instead of silently running a pipeline the user did not ask for.
inline phy_pipeline_effective resolve_phy_pipeline_or_fatal(std::string_view mode,
                                                            std::string_view dft,
                                                            std::string_view ch_est,
                                                            std::string_view equalizer,
                                                            std::string_view ldpc,
                                                            std::string_view device_grid,
                                                            std::string_view receiver       = "auto",
                                                            std::string_view receiver_model = "")
{
  const phy_pipeline_request            request{std::string(mode),
                                     std::string(dft),
                                     std::string(ch_est),
                                     std::string(equalizer),
                                     std::string(ldpc),
                                     std::string(device_grid),
                                     std::string(receiver),
                                     std::string(receiver_model)};
  std::string                           error;
  std::optional<phy_pipeline_effective> resolved =
      resolve_phy_pipeline(request, query_phy_backend_availability(), error);
  if (!resolved.has_value()) {
    report_fatal_error("Invalid UL PHY pipeline configuration: {}", error);
  }
  return *resolved;
}

/// \brief Resolves the effective configuration of the given expert-phy knobs (aborting on a conflict).
///
/// Both sides of the lower PHY / upper PHY boundary resolve their backends through this single entry point, so they
/// cannot drift apart (the DFT backend is consumed by the lower PHY, through the radio-unit configuration).
template <typename ExpertPhyConfig>
phy_pipeline_effective resolve_phy_pipeline_or_fatal(const ExpertPhyConfig& config)
{
  return resolve_phy_pipeline_or_fatal(config.phy_pipeline,
                                       config.pusch_dft_type,
                                       config.pusch_channel_estimator_algo,
                                       config.pusch_channel_equalizer_backend,
                                       config.ldpc_decoder_type,
                                       config.device_resource_grid,
                                       config.pusch_receiver_backend,
                                       config.pusch_receiver_model);
}

} // namespace ocudu
