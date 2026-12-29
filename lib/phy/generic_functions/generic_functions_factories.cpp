// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "ocudu/phy/generic_functions/generic_functions_factories.h"
#if defined(OCUDU_VDSP_DFT)
#include "dft_processor_vdsp.h"
#endif
#include "dft_processor_generic_impl.h"
#include "ocudu/support/error_handling.h"

#ifdef HAVE_FFTW
#include "dft_processor_fftw_impl.h"
#endif // HAVE_FFTW

#ifdef HAVE_FFTZ
#include "dft_processor_fftz_impl.h"
#endif // HAVE_FFTZ

#if defined(OCUDU_METAL_DFT)
#include "metal/dft_processor_metal.h"
#endif // OCUDU_METAL_DFT

#ifdef HAVE_HWY
#include "dft_hwy/dft_processor_hwy_impl.h"
#endif // HAVE_HWY

// Check if any Clang sanitizer is enabled.
#ifdef __has_feature
#if __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer) || __has_feature(realtime_sanitizer) ||         \
    __has_feature(address_sanitizer)
#define ANY_SANITIZER
#endif

// Check if any GCC sanitizer is enabled.
#else
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#define ANY_SANITIZER
#endif
#endif

using namespace ocudu;

namespace {

class dft_processor_factory_generic : public dft_processor_factory
{
public:
  std::unique_ptr<dft_processor> create(const dft_processor::configuration& config) override
  {
    std::unique_ptr<dft_processor_generic_impl> dft = std::make_unique<dft_processor_generic_impl>(config);
    if (!dft->is_valid()) {
      return nullptr;
    }
    return dft;
  }
};

#ifdef HAVE_HWY
class dft_processor_factory_hwy : public dft_processor_factory
{
public:
  explicit dft_processor_factory_hwy(int64_t target_) : target(target_) {}

  std::unique_ptr<dft_processor> create(const dft_processor::configuration& config) override
  {
    return create_dft_processor_hwy(config, target);
  }

private:
  /// Highway target of the processors.
  int64_t target;
};
#endif // HAVE_HWY

#ifdef HAVE_FFTW
class dft_processor_factory_fftw : public dft_processor_factory
{
  dft_processor_fftw_configuration fftw_config;

public:
  dft_processor_factory_fftw(const std::string& optimization_flag,
                             double             plan_creation_timeout_s,
                             bool               avoid_wisdom,
                             const std::string& wisdom_filename)
  {
    fftw_config.avoid_wisdom            = avoid_wisdom;
    fftw_config.wisdom_filename         = wisdom_filename;
    fftw_config.plan_creation_timeout_s = plan_creation_timeout_s;

    if ((optimization_flag == "") || (optimization_flag == "estimate")) {
      fftw_config.optimization_flag = fftw_plan_optimization::fftw_estimate;
    } else if (optimization_flag == "measure") {
      fftw_config.optimization_flag = fftw_plan_optimization::fftw_measure;
    } else if (optimization_flag == "exhaustive") {
      fftw_config.optimization_flag = fftw_plan_optimization::fftw_exhaustive;
    } else {
      report_error("Invalid FFTW optimization flag: {}\n", optimization_flag);
    }
  }

private:
  std::unique_ptr<dft_processor> create(const dft_processor::configuration& dft_config) override
  {
    return std::make_unique<dft_processor_fftw_impl>(fftw_config, dft_config);
  }
};
#endif // HAVE_FFTW

#ifdef HAVE_FFTZ
class dft_processor_factory_fftz : public dft_processor_factory
{
  dft_processor_fftz_configuration fftz_config;

public:
  dft_processor_factory_fftz()
  {
    // Disable bit reproducibility mode and enable maximum optimization level.
    fftz_config.bit_reproducibility = false;
    fftz_config.opt_level           = 3;
  }

private:
  std::unique_ptr<dft_processor> create(const dft_processor::configuration& dft_config) override
  {
    return std::make_unique<dft_processor_fftz_impl>(fftz_config, dft_config);
  }
};
#endif // HAVE_FFTZ

#if defined(OCUDU_METAL_DFT)
class dft_processor_factory_metal : public dft_processor_factory
{
public:
  dft_processor_factory_metal() : fallback(create_dft_processor_factory())
  {
    report_fatal_error_if_not(fallback != nullptr, "Failed to create the fallback DFT factory.");
  }

private:
  std::unique_ptr<dft_processor> create(const dft_processor::configuration& dft_config) override
  {
    // The Metal kernel covers power-of-two sizes up to its threadgroup budget; everything
    // else (e.g. the PRACH FFT sizes) falls back transparently.
    if (dft_processor_metal::is_supported_size(dft_config.size)) {
      auto dft = std::make_unique<dft_processor_metal>(dft_config);
      if (dft->is_valid()) {
        return dft;
      }
    }
    return fallback->create(dft_config);
  }

  std::shared_ptr<dft_processor_factory> fallback;
};
#endif // OCUDU_METAL_DFT

#if defined(OCUDU_VDSP_DFT)
/// \brief Decorator that runs the vDSP-backed DFT for the sizes it covers and the CPU chain for the rest.
///
/// Apple only, and on by default there (dev doc 6.231). Modelled on dft_processor_factory_metal: the
/// accelerator is a DECORATOR over the CPU chain, never part of it, so a configuration vDSP cannot take
/// (any length that is not f * 2^n with f in {1, 3, 5, 15} - 18432, which this tree uses, is one) falls
/// back transparently instead of failing. dft_processor_vdsp::is_valid() is what decides: the constructor
/// declines a size it cannot take.
class dft_processor_factory_vdsp : public dft_processor_factory
{
public:
  dft_processor_factory_vdsp() : fallback(create_dft_processor_factory_cpu())
  {
    report_fatal_error_if_not(fallback != nullptr, "Failed to create the fallback DFT factory.");
  }

private:
  std::unique_ptr<dft_processor> create(const dft_processor::configuration& dft_config) override
  {
    if (dft_processor_vdsp::is_supported_size(dft_config.size)) {
      auto dft = std::make_unique<dft_processor_vdsp>(dft_config);
      if (dft->is_valid()) {
        return dft;
      }
    }
    return fallback->create(dft_config);
  }

  std::shared_ptr<dft_processor_factory> fallback;
};
#endif // OCUDU_VDSP_DFT

} // namespace

namespace {

/// The ONE place the accelerator decision is made (dev doc 6.231). OCUDU_DFT_BACKEND=vdsp forces it on,
/// =generic forces it off, unset means the platform default - which is ON for Apple. Everything else in this
/// file and the startup banner read this, so what a leg reports cannot drift from what it built.
bool vdsp_backend_requested()
{
#if defined(OCUDU_VDSP_DFT)
  const char* backend = std::getenv("OCUDU_DFT_BACKEND");
  return (backend == nullptr) || (std::strcmp(backend, "vdsp") == 0);
#else  // OCUDU_VDSP_DFT
  return false;
#endif // OCUDU_VDSP_DFT
}

} // namespace

std::shared_ptr<dft_processor_factory> ocudu::create_dft_processor_factory()
{
  return create_dft_processor_factory("auto");
}

const char* ocudu::create_dft_processor_factory_backend_name()
{
  if (vdsp_backend_requested() && (create_dft_processor_factory_vdsp() != nullptr)) {
    return "vdsp";
  }
  if (create_dft_processor_factory_hwy() != nullptr) {
    return "hwy";
  }
  if (create_dft_processor_factory_fftw() != nullptr) {
    return "fftw";
  }
  if (create_dft_processor_factory_fftz() != nullptr) {
    return "fftz";
  }
  return "generic";
}

std::shared_ptr<dft_processor_factory> ocudu::create_dft_processor_factory_cpu()
{
  std::shared_ptr<dft_processor_factory> dft_proc_factory;

  if ((dft_proc_factory = create_dft_processor_factory_fftw())) {
    return dft_proc_factory;
  }

  if ((dft_proc_factory = create_dft_processor_factory_fftz())) {
    return dft_proc_factory;
  }

  return create_dft_processor_factory_generic();
}

std::shared_ptr<dft_processor_factory> ocudu::create_dft_processor_factory_vdsp()
{
#if defined(OCUDU_VDSP_DFT)
  return std::make_shared<dft_processor_factory_vdsp>();
#else  // OCUDU_VDSP_DFT
  return nullptr;
#endif // OCUDU_VDSP_DFT
}

std::shared_ptr<dft_processor_factory> ocudu::create_dft_processor_factory_generic()
{
  return std::make_shared<dft_processor_factory_generic>();
}

std::shared_ptr<dft_processor_factory> ocudu::create_dft_processor_factory_fftw(const std::string& optimization_flag,
                                                                                double plan_creation_timeout_s,
                                                                                bool   avoid_wisdom,
                                                                                const std::string& wisdom_filename)
{
#ifdef HAVE_FFTW
  return std::make_shared<dft_processor_factory_fftw>(
      optimization_flag, plan_creation_timeout_s, avoid_wisdom, wisdom_filename);
#else  // HAVE_FFTW
  return nullptr;
#endif // HAVE_FFTW
}

std::shared_ptr<dft_processor_factory> ocudu::create_dft_processor_factory_fftz()
{
#ifdef HAVE_FFTZ
  return std::make_shared<dft_processor_factory_fftz>();
#else  // HAVE_FFTZ
  return nullptr;
#endif // HAVE_FFTZ
}

std::shared_ptr<dft_processor_factory> ocudu::create_dft_processor_factory_metal()
{
#if defined(OCUDU_METAL_DFT)
  return std::make_shared<dft_processor_factory_metal>();
#else  // OCUDU_METAL_DFT
  return nullptr;
#endif // OCUDU_METAL_DFT
}

std::shared_ptr<dft_processor_factory> ocudu::create_dft_processor_factory_hwy(const std::string& arch)
{
#ifdef HAVE_HWY
  int64_t target = resolve_dft_processor_hwy_target(arch);
  if (target == 0) {
    return nullptr;
  }
  return std::make_shared<dft_processor_factory_hwy>(target);
#else  // HAVE_HWY
  return nullptr;
#endif // HAVE_HWY
}

std::string ocudu::get_dft_processor_hwy_architectures()
{
#ifdef HAVE_HWY
  return list_dft_processor_hwy_architectures();
#else  // HAVE_HWY
  return "";
#endif // HAVE_HWY
}

std::shared_ptr<dft_processor_factory> ocudu::create_dft_processor_factory_fftw()
{
#if !defined(BUILD_TYPE_RELEASE) || !defined(__x86_64__) || defined(ANY_SANITIZER)
  return create_dft_processor_factory_fftw_slow();
#else
  return create_dft_processor_factory_fftw_fast();
#endif
}

std::shared_ptr<dft_processor_factory> ocudu::create_dft_processor_factory(const std::string& type)
{
  if (type == "hwy") {
    return create_dft_processor_factory_hwy();
  }
  if (type.rfind("hwy:", 0) == 0) {
    // The architecture follows the colon.
    return create_dft_processor_factory_hwy(type.substr(4));
  }
  if (type == "fftw") {
    return create_dft_processor_factory_fftw();
  }
  if (type == "fftw_fast") {
    return create_dft_processor_factory_fftw_fast();
  }
  if (type == "fftw_slow") {
    return create_dft_processor_factory_fftw_slow();
  }
  if (type == "fftz") {
    return create_dft_processor_factory_fftz();
  }
  if (type == "generic") {
    return create_dft_processor_factory_generic();
  }
  if (type == "cpu") {
    return create_dft_processor_factory_cpu();
  }
  if (type == "vdsp") {
    return create_dft_processor_factory_vdsp();
  }
  if ((type == "metal") || (type == "gpu")) {
    return create_dft_processor_factory_metal();
  }
  if (type != "auto") {
    return nullptr;
  }

  if (vdsp_backend_requested()) {
    if (std::shared_ptr<dft_processor_factory> vdsp_factory = create_dft_processor_factory_vdsp()) {
      return vdsp_factory;
    }
  }

  std::shared_ptr<dft_processor_factory> dft_proc_factory = create_dft_processor_factory_hwy();
  if (!dft_proc_factory) {
    dft_proc_factory = create_dft_processor_factory_fftw();
  }
  if (!dft_proc_factory) {
    dft_proc_factory = create_dft_processor_factory_fftz();
  }
  if (!dft_proc_factory) {
    dft_proc_factory = create_dft_processor_factory_generic();
  }
  return dft_proc_factory;
}
