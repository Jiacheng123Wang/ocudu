#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Train the depth-3 network: the contract's plane in, LLRs and the reporting heads out.

What this trains, per `model_network_design.md` section 0.2 and `design` section 3.2:

* the main head is trained with per-bit BCE against the SCRAMBLED coded bits, whose labels are
  `1 - b` because the chain reads a positive LLR as bit 0. The logit IS the LLR, so nothing is
  converted at inference;
* the channel-estimate head is trained with NMSE against the channel divided by the reference
  amplitude, on the allocated resource elements only: everywhere else the contract does not
  constrain it;
* the post-equalization noise head is trained in `log10` against the chain's own zero-forcing
  form, and its targets outside the representable window are excluded rather than clipped
  (`depth3_loss.noise_shape_target`).

The inputs are built by the same functions the dataset builder and the seam use (`depth3`), so
the trainer cannot drift from the contract by having its own idea of the layout.

The revision-version note: the labels are the SCRAMBLED bits and therefore in the scrambling
domain, which is where the contract's LLRs live. Descrambling happens after this unit, as
`memo_01` section 3 records.

Usage
-----
    train_depth3.py --train <npz> --val <npz> --out <dir> [--epochs 150] [--max-train N]
                    [--blocks 18] [--modulation 256QAM] [--no-aux]

Platforms
---------
The same command line runs on Ubuntu (CUDA) and on macOS (Apple Silicon), and the training arithmetic is
the same on both: the loss, the gradients and the LLR scaling are float32, `--dtype` means what it always
meant, `ChannelGate` keeps its fp32 product, and every custom layer serialises exactly as before. Only
three decisions are taken per platform, and none of them can change a number the model computes:

* `--jit` still defaults to on. On Linux the resolved value is the requested one, because XLA there is the
  measured 1.3x-2x of the epoch time. On macOS XLA is off unless `--jit` is written out: `tensorflow-metal`
  registers no XLA device, so a compiled step is either rejected or run on the CPU with copies around it.
  An explicit `--jit` is honoured, self-tested before the first batch, and degraded with a printed reason
  if the compiled graph still cannot run.
* `--workers 0` keeps the serial batch loop on Linux, which is what was measured there. On macOS it selects
  a small thread count (a quarter of the cores, capped at three) instead, because the per-sample work is
  NumPy and releases the GIL while the accelerator waits; more threads than that measured SLOWER, since only
  one can hold the GIL. An explicit `--workers N` is respected on both platforms.
* the Apple Neural Engine does NOT train anything. It has no backward-pass kernels and this loop never
  schedules onto it: the step runs on the Apple GPU (through `tensorflow-metal`) and on the CPU. The ANE is
  the INFERENCE target of `export_deployment()` / `export_buckets()`, whose fp16 `mlprogram` CoreML
  schedules on it -- the folded gains, the avoided extra operators and the static-width buckets exist for
  that graph, not for training.
* the Apple GPU is used only when `tensorflow-metal` is installed AND `--no-gpu` is not given, and on this
  project's measurements it is usually the WRONG choice for the deployment network. On an M4 Pro with
  tensorflow-metal 1.2.0 and TensorFlow 2.18.1: 4.93 s/epoch on the Metal GPU against 2.63 s/epoch on the
  CPU at c_hid 32 and batch 8, closing to 1.16x at batch 128, and only overtaking the CPU at c_hid 128 with
  batch 32 (1.37x). The reason is arithmetic intensity: eighteen 3x3 depthwise blocks over 612x14 elements
  are a long chain of small kernels, and Metal's per-kernel command overhead dominates. The startup banner
  therefore prints the PLACEMENT, so every run says which device it actually got. `--dtype float16` is
  refused on macOS: `tensorflow-metal` segfaults in its half-precision binary op (upstream bug, the
  unmodified script crashes the same way), and training in float32 costs nothing because the exported
  bundle is fp16 regardless.
"""

# The shared DSP utilities (dmrs, synth, labels, LDPC) still live in the AI-CE training tree; this is
# the single place that knows where, so the import below is not a hidden path dependency.
import depth3_paths
depth3_paths.add_ce_shared()
import argparse
import base64
import collections
import json
import math
import operator
import os
import platform
import re
import shutil
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import tensorflow as tf

import dd_label as DL              # noqa: E402
import depth3 as D3
import fast_label as FL                # noqa: E402
import pusch_uci as UCI            # noqa: E402
import depth3_loss as L            # noqa: E402
import ldpc_decode as LD           # noqa: E402
import synth as SN                 # noqa: E402
from coded_bler import CodedBler # noqa: E402  (decoder side, no TensorFlow)
import code_loss as CL             # noqa: E402  (the decoder-in-the-loop loss)
# The canonical LayerScale for this workstream lives next to the refiner that needed it first.
from train_refiner import Scale    # noqa: E402

NOF_SYMBOLS = D3.NOF_SYMBOLS
# THE DECODER THRESHOLDS, MEASURED RATHER THAN ASSUMED (2026-11-07). The 50% block-error crossing of the classical chain on
# the NOMINAL signal-to-noise ratio, computed over every AMC leg of the s2 corpus: 1,114,092 unique receptions joined from the
# mother sets to their dump indices by capture id, thirty-five legs, with the per-leg spread on 256QAM running 17.8 to 23.5 dB,
# which is why one leg is not enough. Adding the twenty-five fixed-MCS legs (776,514 more receptions, all QPSK) moves QPSK by
# 0.06 dB and the other three by nothing. The values are on `snr_nominal` -- the same variable the datasets carry -- and the
# measured-SINR variant of the same table is 9 dB away on QPSK, so mixing the two scales would be a silent error.
# Recompute with `work_tmp/measurement/measure_thresholds.py` when more captures land.
THR_QM = {"QPSK": -3.16, "16QAM": 6.61, "64QAM": 13.38, "256QAM": 20.91}

DILATIONS = (1, 2, 4, 8)

# THE ONE PLATFORM FLAG. Every decision that may differ between the Ubuntu/CUDA reference box and an Apple
# Silicon machine reads this, and every one of those decisions is outside the numbers the model computes.
IS_DARWIN = sys.platform == "darwin"

# The reverse of `D3.BITS_PER_SYMBOL`, built once. `Batches.modulation_of` used to rebuild it on every call,
# and it is called once per sample by the loader and once per row by the coded-BLER path.
_MODULATION_OF_QM = {bits: name for name, bits in D3.BITS_PER_SYMBOL.items()}

# HOW MANY PER-BATCH LOSSES ARE ACCUMULATED BEFORE ONE DEVICE-TO-HOST TRANSFER (see the epoch loop).
# ONE FLUSH PER SIXTY-FOUR BATCHES, RATHER THAN ONE PER BATCH AND RATHER THAN ONE PER EPOCH, because the two
# extremes both cost something real: `float(total)` per batch is a device synchronisation that stops the host
# from running ahead into the next batch (the original form), and one transfer per epoch either keeps one
# device tensor per batch alive or -- as a `tf.Variable` slice write, which measured 60 us a batch against
# 0.3 us for `float()` on an idle CPU -- pays an eager assignment per batch. At 64 the host still pipelines
# 64 steps ahead, at most 64 scalar tensors are alive, and the read-back is one `tf.stack` plus one copy.
# Measured on the CPU backend: 1.1 us a batch, against 0.3 for the per-batch `float()` and 60 for the
# variable; on the GPU backends this replaces a full synchronisation per batch, which is the point.
LOSS_ACCUMULATION = 64


def parse_dilations(text):
    """`--dilations "1,2,4,8,16,32"` as a tuple, or the default cycle when the flag is empty.

    THE MAXIMUM DILATION WAS NEVER JUSTIFIED AGAINST A MEASUREMENT. The chain stops at 8 because that
    was the cycle the first draft picked, which reaches a 127-subcarrier receptive field; the corpus
    later measured the channel's coherence length at 150-300 subcarriers (`model_network_design` 30.3,
    |rho| = 0.97 at lag 20), so the network cannot see one full coherence interval. Dilation costs
    neither parameters nor multiply-adds (`model_network_design` 27.3: 372 -> 369 us for RF 37 -> 127),
    which is why extending it is the cheapest lever left -- but the value has to be measurable, so it
    is a knob now and the receptive field is printed with every run.
    """
    if not text.strip():
        return DILATIONS
    values = tuple(int(part) for part in text.split(",") if part.strip())
    if not values or min(values) < 1:
        raise SystemExit(f"--dilations {text}: every entry must be a positive integer")
    return values


def receptive_field(blocks, dilations, ksize=3):
    """Subcarriers one output position can see: 1 + sum((k-1)*d) over the block cycle.

    The kernel side matters: a k=5 mixing layer reaches two subcarriers further each side per unit of dilation,
    so the same dilation cycle buys twice the field. The report would otherwise understate a k=5 run.
    """
    return 1 + (ksize - 1) * sum(dilations[i % len(dilations)] for i in range(blocks))


def recurrent_dilations(recurrent_blocks, recurrent_loops, dilations):
    """The effective dilation sequence of the statically unrolled recurrent trunk.

    The shared stage's cycle repeats every `recurrent_blocks`, so the effective depth is
    `recurrent_blocks * recurrent_loops` and the same six-rate pattern is walked once per loop. The receptive field is
    the product of that sequence -- NOT `receptive_field(recurrent_blocks*recurrent_loops, ...)` if the two happened to
    disagree, and not the super-block's field either, because depth accumulates across iterations.
    """
    if recurrent_loops <= 0:
        return [dilations[i % len(dilations)] for i in range(recurrent_blocks)]
    return [dilations[i % len(dilations)] for i in range(recurrent_blocks)] * recurrent_loops


def _flag_was_given(argv, *flags):
    """Whether one of `flags` was written on the command line, in the `--flag` or the `--flag=v` form.

    argparse cannot answer this: `--jit` is a `BooleanOptionalAction` whose default is `True`, so the parsed
    value is `True` whether the user asked for XLA or said nothing at all. macOS has to tell those apart --
    silence means "take the safe default here", an explicit `--jit` means "I want to measure it" -- and the
    presence of the token in argv is the only place that distinction still exists.
    """
    for token in argv:
        for flag in flags:
            if token == flag or token.startswith(flag + "="):
                return True
    return False


def resolve_xla(requested, argv):
    """The `jit_compile` state this run will use, plus the reason when it differs from the request.

    LINUX IS UNCHANGED: the request is the answer. XLA there is the measured 1.3x-2x of the epoch time and
    the CUDA build's XLA produced those numbers, so this function must not be able to touch it.
    MACOS RESOLVES INSTEAD. `tensorflow-metal` registers no XLA device, so `jit_compile=True` compiles the
    step for whatever backend XLA can find (the CPU) and then copies every tensor across for the Metal ops;
    a graph this wide can also fail to compile outright. The project has already measured what XLA-on-a-CPU
    costs: 1.43-1.48x on the CUDA box and 6.2x SLOWER on the laptop CPU (README section 3, design section
    19.219). That was measured again on an M4 Pro with TF 2.18.1: compiling the c32 step with XLA and running
    it on the CPU took 89.5 ms a sample against 12.1 ms without, 7.4x slower, so leaving it off is not merely
    the safe choice there -- it is the fast one. XLA is therefore off unless `--jit` is written out, and an
    explicit request is honoured -- `xla_self_test` then proves the backend can compile at all before the
    first batch is paid for.
    """
    if not IS_DARWIN:
        return bool(requested), None
    if _flag_was_given(argv, "--jit", "--no-jit"):
        return bool(requested), None
    return False, ("off by default on macOS: tensorflow-metal exposes no XLA device, so a compiled step "
                   "runs on the CPU with copies around it; pass --jit to force it")


def xla_self_test():
    """Compile one trivial function with XLA, and report whether this backend can do it at all.

    Called only when XLA was asked for ON MACOS. Without it, a run whose step cannot be compiled fails at
    the first batch, after the dataset is mapped and the model built; the same failure is available here in
    a few milliseconds, where it degrades the run instead of ending it.
    """
    try:
        @tf.function(jit_compile=True)
        def probe(value):
            return tf.reduce_sum(value * value)
        probe(tf.ones((2, 2), dtype=tf.float32)).numpy()
        return True, ""
    except Exception as err:  # noqa: BLE001 - a compile failure must degrade, never kill the run
        return False, f"{type(err).__name__}: {err}"


def configure_macos_runtime():
    """The backend settings an Apple Silicon run wants, and a description of what was found.

    Called on macOS only, before anything is built or run. Nothing here changes a number: it asks the Metal
    plugin for growth-based allocation (so a long run does not claim the whole unified-memory pool up front)
    and records which devices accepted it. Both calls are guarded -- a trainer that refuses to start because
    a memory hint is unsupported on this plugin version would be worse than one that trains.
    """
    facts = {"machine": platform.machine(), "tensorflow": tf.__version__, "numpy": np.__version__,
             "gpus": [], "growth": []}
    try:
        gpus = tf.config.list_physical_devices("GPU")
    except Exception:  # noqa: BLE001 - a device query must never decide whether the run happens
        gpus = []
    facts["gpus"] = [device.name for device in gpus]
    for device in gpus:
        try:
            tf.config.experimental.set_memory_growth(device, True)
            facts["growth"].append(device.name)
        except Exception:  # noqa: BLE001 - not every plugin implements it, and that is not an error
            pass
    return facts


def pipeline_defaults(args):
    """The `(workers, prefetch)` the batch loader will run with.

    LINUX IS THE COMMAND LINE, UNCHANGED: `--workers 0` keeps the serial loop and `--prefetch 0` means twice
    the worker count, exactly as the call sites used to spell it.
    MACOS SUBSTITUTES A DEFAULT FOR `--workers 0`, AND IT IS A SMALL ONE. The per-sample work is NumPy and
    releases the GIL, so a second thread genuinely overlaps the first one's C time with its Python time -- but
    only one thread can hold the GIL, and past the point where that is the limiter every extra thread adds
    context switches and competes for the same unified-memory bandwidth. Measured on a 14-core Apple Silicon
    host, 200 samples, `Batches.epoch` at batch 8: 0.650 ms/sample serially, 0.430 at two threads, 0.412 at
    three, 0.419 at four and 0.552 at six (51-PRB samples), with the same shape on a mixed-allocation set
    (0.401 / 0.308 / 0.360 / 0.408 / 0.516). Six threads is therefore WORSE than no threads, which is the trap
    this default exists to avoid: a quarter of the cores, capped at three. An explicit `--workers N` is
    respected exactly as on Linux -- including `--workers 1`, which is how a serial loader is asked for on
    macOS, since 0 there selects this default.
    """
    workers = int(args.workers)
    if IS_DARWIN and workers == 0:
        workers = max(1, min(3, (os.cpu_count() or 1) // 4))
    prefetch = int(args.prefetch) or (2 * workers)
    return workers, prefetch


# True when `--no-gpu` successfully hid the GPUs; the banner says so rather than pretending the device
# list is empty, because the Metal plugin keeps listing its GPU after it has been made invisible.
_GPU_HIDDEN = False


def hide_gpus():
    """Make every GPU device invisible to this process, before the runtime is initialised.

    THE GPU IS NOT AUTOMATICALLY THE FASTER DEVICE FOR THIS NETWORK. Measured on an M4 Pro with
    tensorflow-metal 1.2.0 and TensorFlow 2.18.1 at c_hid 32, batch 8: 4.93 s/epoch on the Metal GPU
    against 2.63 s/epoch on the CPU; the GPU only overtakes at c_hid 128 with batch 32. Without this
    switch the only way to get the faster path on a machine that has the plugin installed is to uninstall
    it. `set_visible_devices` only works before the first op, which is why `main` calls this immediately
    after parsing, ahead of the memory-growth request and the XLA self-test.
    """
    global _GPU_HIDDEN
    try:
        tf.config.set_visible_devices([], "GPU")
        _GPU_HIDDEN = True
        return True
    except Exception as err:  # noqa: BLE001 - a failed switch must not end the run
        print(f"gpus: --no-gpu could not hide the GPU ({type(err).__name__}: {err}); TensorFlow will "
              f"place ops wherever it decides", flush=True)
        return False


def allow_metal_fp16():
    """Whether the user has explicitly accepted the macOS fp16 crash path (see the guard in `main`)."""
    return os.environ.get("DEPTH3_ALLOW_METAL_FP16") == "1"


def probe_compute_device():
    """The device a matrix multiply is actually placed on, asked of TensorFlow instead of assumed.

    THIS SCRIPT CANNOT TURN THE GPU ON. `tensorflow-metal` is a separate pluggable device: a plain `tensorflow`
    wheel on macOS has no GPU device at all, and every op then runs on the CPU, several times slower per epoch,
    without a single line in the log saying so. That is how a CPU-only "macOS run" gets recorded as if it were a
    GPU measurement. `Tensor.device` reports the placement TensorFlow chose for a 64x64 matmul -- `GPU:0` when
    the Metal plugin is loaded, `CPU:0` when it is not -- and that placement is what the training step gets too:
    the step is made of the same convolutions and matrix multiplies.
    """
    try:
        product = tf.linalg.matmul(tf.ones((64, 64)), tf.ones((64, 64)))
        return str(product.device).rsplit("device:", 1)[-1]
    except Exception as err:  # noqa: BLE001 - a diagnostic must never end a run
        return f"unknown ({type(err).__name__})"


def report_macos_runtime(facts, workers, prefetch, jit):
    """Say what this process is running on, in one block, ON MACOS ONLY.

    The Ubuntu log lines are the record of recorded runs and gain nothing from a platform banner, so the
    banner exists only where the platform is the new variable. These lines answer "why is this run different"
    before the model is built, and they state the one thing about the Apple Neural Engine that has to be
    unambiguous: it does not run a backward pass, so nothing in this loop schedules onto it.
    """
    if not IS_DARWIN:
        return
    gpu = facts["gpus"][0] if facts["gpus"] else "none (CPU only)"
    if _GPU_HIDDEN:
        # The plugin still lists the device, so the list alone would claim a GPU this run cannot use.
        gpu = f"{gpu} (hidden by --no-gpu)"
    growth = ", memory growth on" if facts["growth"] else ""
    # THE PLACEMENT, NOT THE INTENTION. Without `tensorflow-metal` there is no GPU device to place anything on,
    # and a GPU device with a matmul still placed on the CPU is a plugin problem -- both are said here rather
    # than left to be inferred from a slow epoch (see `probe_compute_device`).
    placement = probe_compute_device()
    if _GPU_HIDDEN:
        carries = "hidden by --no-gpu, so the CPU carries the step"
    elif placement.startswith("GPU"):
        carries = "the Apple GPU carries the step"
    else:
        carries = "the CPU carries the step -- install tensorflow-metal to use the Apple GPU"
    print(f"platform: macOS ({facts['machine']}), tensorflow {facts['tensorflow']}, numpy {facts['numpy']}")
    print(f"platform: Apple GPU: {gpu}{growth}")
    print(f"platform: compute placement: a 64x64 matmul lands on {placement} ({carries})")
    print(f"platform: training runs on the {'Apple GPU and the CPU' if placement.startswith('GPU') else 'CPU'}, "
          f"xla {'on' if jit else 'off'}; the Apple Neural Engine does NOT train -- it has no "
          f"backward-pass kernels")
    print("platform: the ANE serves INFERENCE only: CoreML schedules the mlprogram written by "
          "export_deployment()/--export-buckets")
    print(f"platform: batch pipeline {workers} thread(s), prefetch {prefetch} batch(es); the per-sample "
          f"NumPy work releases the GIL")



@tf.keras.utils.register_keras_serializable(package="ocudu")
class ChannelGate(tf.keras.layers.Layer):
    """Scale a feature map by a per-channel gate.

    WHY A LAYER AND NOT A MULTIPLY. A broadcast `Multiply` of the fp16 map by the fp16 gate converts to a coreml
    `mul` whose gate operand comes out as float32, and the conversion fails with "the named input y must have the
    same data type as the named input x". Both operands are promoted to fp32 here and the product is cast back to
    the map's dtype, which is what the converted `mul` needs (see the note in `call`).
    """

    def call(self, inputs):
        # THE PRODUCT IS TAKEN IN FP32 AND CAST BACK. Matching the gate to the map's dtype is not enough: the
        # converter lowers the sigmoid path to fp32 on its own, so whichever operand is cast, the `mul` still ends up
        # with one fp32 and one fp16 input and conversion refuses it. Promoting both operands makes the multiplication
        # unambiguous, and the single cast back to the map's dtype is exact for a value in [0, 1].
        #
        # THIS IS ALSO WHAT MAKES A MIXED-PRECISION RUN SAFE, ON EITHER PLATFORM. `--dtype float16` under
        # `--se` keeps the gate's arithmetic in fp32 and the map's dtype at the output, so the macOS work
        # (which does not touch this call) cannot make the exported graph's `mul` operands disagree, and the
        # gate's gradient cannot be taken in a half precision that underflows.
        x, gate = inputs
        scaled = tf.cast(x, tf.float32) * tf.cast(gate, tf.float32)
        return tf.cast(scaled, x.dtype)

    def get_config(self):
        # Keras refuses to serialize a Layer subclass that has no get_config, and a .keras file that cannot be
        # written is a run whose checkpoints cannot be averaged or exported.
        return super().get_config()


@tf.keras.utils.register_keras_serializable(package="ocudu")
class MaskedGlobalAverage(tf.keras.layers.Layer):
    """Squeeze over the allocation mask instead of the whole window.

    WHAT IT WEIGHTS BY, PRECISELY. It divides a weighted average by channel `SP_ALLOCATION` of the tensor it is
    APPLIED TO. The trunk applies it to a block's output, which has `c_hid` channels, so that channel is a learned
    feature rather than the plane's 0/1 allocation: this layer is a learned positional attention, not an allocation
    mask, and a bucket's gate therefore differs from the full band's. `MaskedGlobalAverageOnPlane` is the variant that
    reads the mask from the input plane (`--se-squeeze alloc2`).

    Selected by `--se-squeeze alloc`; the default `global` keeps every existing checkpoint byte-compatible, and this
    one is kept as it is because a checkpoint trained under it must keep loading and computing what it was trained on.
    """

    def call(self, x):
        m = x[..., D3.SP_ALLOCATION:D3.SP_ALLOCATION + 1]
        num = tf.reduce_sum(x * m, axis=[1, 2])
        den = tf.reduce_sum(m, axis=[1, 2])
        return num / (den + 1e-6)

    def get_config(self):
        return super().get_config()


@tf.keras.utils.register_keras_serializable(package="ocudu")
class MaskedGlobalAverageOnPlane(tf.keras.layers.Layer):
    """Average a feature map over the allocation mask the MODEL INPUT carries.

    WHY THIS EXISTS. `--se-squeeze alloc` applies `MaskedGlobalAverage` to the block's output, so the "mask" it
    divides by is channel `SP_ALLOCATION` of a c_hid feature map: a learned channel that happens to sit at that
    index, not the dataset's 0/1 allocation. This layer takes the input plane as its second argument instead, so the
    weights are the allocation itself. Every field the statistic reads then lies inside the allocation, which is what
    makes the gate independent of how much of the band a bucket keeps.

    Inputs are the feature map `(batch, width, symbols, channels)` and the plane `(batch, width, symbols, in_channels)`;
    the output is one vector per sample, so it plugs into the same excite that follows `MaskedGlobalAverage`.
    """

    def __init__(self, channel, **kwargs):
        super().__init__(**kwargs)
        self.channel = int(channel)

    def get_config(self):
        return {**super().get_config(), "channel": self.channel}

    def call(self, inputs):
        x, plane = inputs
        mask = tf.cast(plane[..., self.channel], x.dtype)[..., None]
        numerator = tf.reduce_sum(x * mask, axis=[1, 2])
        denominator = tf.reduce_sum(mask, axis=[1, 2])
        return numerator / (denominator + 1e-6)


@tf.keras.utils.register_keras_serializable(package="ocudu")
class StepBias(tf.keras.layers.Layer):
    """The per-iteration channel bias of a STATICALLY UNROLLED recurrent trunk.

    WHY A LAYER AND NOT A CONSTANT. The recurrent stage is called K times with one shared set of weights, so the only
    thing that distinguishes iteration k from iteration k+1 is this bias. It starts at zero, which makes iteration zero
    compute exactly the plain stage; the trainer then decides how much of a per-depth offset each iteration needs. The
    layer holds one C-vector, so the whole modulation costs K*C parameters (192 at c32, K=6) and one add per iteration.

    It is a Layer subclass rather than an Add of a trainable weight because Keras has no functional form of "add this
    variable", and a Lambda cannot be deserialised -- the checkpoints of this project must load in the exporter, the
    probe scripts and the resume path alike (see CUSTOM_OBJECTS).
    """

    def __init__(self, channels, **kwargs):
        super().__init__(**kwargs)
        self.channels = int(channels)

    def get_config(self):
        return {**super().get_config(), "channels": self.channels}

    def build(self, input_shape):
        self.bias = self.add_weight(name="bias", shape=(1, 1, 1, self.channels),
                                    initializer="zeros", trainable=True)

    def call(self, x, **kwargs):
        # The cast is a no-op in fp32 and keeps the add well-typed in the fp16 graph the exporter builds (the same
        # lesson as ChannelGate: a constant operand can otherwise come out in the other precision).
        return x + tf.cast(self.bias, x.dtype)


class MaskedSmooth(tf.keras.layers.Layer):
    """A dense local average over one coherence bandwidth, taken only where the allocation actually is.

    WHY THIS AND NOT A BIGGER RECEPTIVE FIELD. The trunk sees 127 subcarriers, but through dilations: its long-range
    taps are sparse, so it cannot compute the dense average that an MMSE estimator performs inside one coherence
    bandwidth (measured 150-300 subcarriers, improvement plan section 8). This layer adds exactly that operation, and
    it is masked: averaging a fixed window at the allocation edge pulls in zeros and would attenuate the estimate,
    which is the artefact that made a naive smoothing test look harmful (section 106). Dividing the masked sum by the
    masked window's own coverage removes it.

    The kernel starts as a boxcar of 1/k -- the physical prior, not noise -- and is then learned. It is one shared
    vector over all channels, so the layer adds k parameters and nothing else.
    """

    def __init__(self, taps, dtype=None, **kwargs):
        super().__init__(dtype=dtype, **kwargs)
        self.taps = int(taps)

    def get_config(self):
        # Without this the first snapshot save fails: Keras 3 refuses to serialise a custom layer that cannot
        # describe its constructor, and the training dies at the end of epoch 1 having produced no checkpoint.
        config = super().get_config()
        config.update({"taps": self.taps})
        return config

    def build(self, input_shape):
        self.kernel = self.add_weight(name="k", shape=(self.taps, 1, 1),
                                      initializer=tf.keras.initializers.Constant(1.0 / self.taps),
                                      trainable=True)

    def call(self, x, **kwargs):
        # The allocation mask is a channel of the spatial plane itself, so the layer reads it from its own input: a
        # Lambda slice would make every checkpoint unserialisable (Keras refuses to deserialise Python lambdas), and
        # the whole measurement pipeline loads these files.
        mask = x[..., D3.SP_ALLOCATION:D3.SP_ALLOCATION + 1]
        channels = tf.shape(x)[-1]
        depth_kernel = tf.tile(self.kernel[:, :, None, :], [1, 1, channels, 1])
        masked = x * mask
        num = tf.nn.depthwise_conv2d(masked, depth_kernel, strides=[1, 1, 1, 1], padding="SAME")
        den = tf.nn.conv2d(mask, self.kernel[:, :, :, None], strides=[1, 1, 1, 1], padding="SAME")
        return num / (den + 1e-6), den


@tf.keras.utils.register_keras_serializable(package="ocudu")
class FoldedScaleConv(tf.keras.layers.Layer):
    """A 1x1 convolution whose output channels carry a trainable positive gain.

    `gamma * relu(W x + b)` equals `relu((gamma W) x + gamma b)` while `gamma` stays positive, so
    the LayerScale the residual blocks need costs no operator of its own: the gain folds into the
    convolution's weights. A separate multiply doubles the operator count on the ANE, which
    section 45.8 measured as about 200 us across 18 blocks.

    The gain is parameterised through softplus, which keeps it strictly positive without a
    constraint, and the bias is scaled with it because the scale sits after the affine map.
    """

    def __init__(self, filters, initial_gain=0.1, rank=0, **kwargs):
        super().__init__(**kwargs)
        self.filters = int(filters)
        self.initial_gain = float(initial_gain)
        # LOW-RANK POINTWISE (design section 48, lever D). A `channels x filters` 1x1 costs one
        # multiply-add per output channel per input channel per RE; splitting it into
        # `channels x rank` then `rank x filters` costs 2*rank instead. At c=32 and rank=8 that is
        # 512 of the 1024 multiply-adds removed per block, and the depthwise 3x3's 288 are untouched,
        # so the trunk's per-RE work falls from 1312 to 800 -- 1.64x, not the 2x the raw ratio suggests.
        self.rank = int(rank)

    def get_config(self):
        return {**super().get_config(), "filters": self.filters,
                "initial_gain": self.initial_gain, "rank": self.rank}

    def build(self, input_shape):
        channels = int(input_shape[-1])
        inner = self.rank if self.rank > 0 else channels
        if self.rank > 0:
            # No bias on the factor's first half: the second half carries the affine map, and a bias
            # in between would be absorbed by it anyway (it would only cost an operator on the ANE).
            self.kernel_in = self.add_weight(name="kernel_in", shape=(1, 1, channels, inner),
                                             initializer="glorot_uniform", trainable=True)
        self.kernel = self.add_weight(name="kernel", shape=(1, 1, inner, self.filters),
                                      initializer="glorot_uniform", trainable=True)
        self.bias = self.add_weight(name="bias", shape=(self.filters,), initializer="zeros",
                                    trainable=True)
        # softplus(x) = initial_gain, so training starts where a plain LayerScale would.
        inverse = float(np.log(np.expm1(self.initial_gain)))
        self.gain = self.add_weight(name="gain", shape=(self.filters,),
                                    initializer=tf.keras.initializers.Constant(inverse),
                                    trainable=True)

    def call(self, inputs):
        gamma = tf.nn.softplus(self.gain)
        kernel = self.kernel * gamma[None, None, None, :]
        if self.rank > 0:
            inputs = tf.nn.conv2d(inputs, self.kernel_in, strides=1, padding="SAME")
        return tf.nn.conv2d(inputs, kernel, strides=1, padding="SAME") + gamma * self.bias


# THE CUSTOM OBJECTS EVERY DESERIALISATION SITE MUST PASS. There are three of them -- the resume path, the
# `--export-only` path and every probe script that loads these checkpoints -- and they did not agree: resume
# passed all three classes, `--export-only` passed two and then failed to load any model trained with
# `--smooth-k` ("Could not locate class 'MaskedSmooth'") after training had already been paid for. One dict, so
# a fourth custom layer cannot be added to one site and forgotten at the other. The names are unchanged, which is
# what keeps `depth3_best.keras`, `depth3_last.keras` and `snapshots/*.keras` loadable exactly as before.
CUSTOM_OBJECTS = {"FoldedScaleConv": FoldedScaleConv, "MaskedSmooth": MaskedSmooth,
                  "ChannelGate": ChannelGate, "StepBias": StepBias,
                  "MaskedGlobalAverage": MaskedGlobalAverage,
                  "MaskedGlobalAverageOnPlane": MaskedGlobalAverageOnPlane}


def optimizer_state(optimizer):
    """The optimizer's variables as JSON: name, shape and the float32 bits in base64.

    The bits go through base64 rather than a list of JSON numbers because two arrays of 248 593 entries cost 2.6 MB
    this way against an order of magnitude more as decimal text, and the round trip is exact.
    """
    parts = []
    for var in optimizer.variables:
        array = np.asarray(var.numpy(), dtype=np.float32)
        parts.append({"name": var.path, "shape": [int(n) for n in array.shape],
                      "data": base64.b64encode(array.tobytes()).decode("ascii")})
    return parts


def restore_optimizer_state(optimizer, state):
    """Put a recorded optimizer state back; returns how many variables were restored.

    The caller builds the optimizer first (`build(model.trainable_variables)`), because the slots exist only once
    it knows the variables it updates. Variables are matched by path, and a path this graph does not have is
    skipped: binding a moment to another variable would be worse than leaving it at zero.
    """
    if not state:
        return 0
    by_name = {var.path: var for var in optimizer.variables}
    restored = 0
    for part in state:
        var = by_name.get(part.get("name"))
        if var is None:
            continue
        shape = tuple(int(n) for n in part.get("shape", []))
        array = np.frombuffer(base64.b64decode(part["data"]), dtype=np.float32).reshape(shape)
        var.assign(array.astype(var.dtype))
        restored += 1
    return restored


def init_dense_skip_as_sum(model):
    """Make every dense-connection projection start as a plain sum, so epoch zero IS the residual baseline.

    WHY THIS IS A CURRICULUM AND NOT A CHANGE OF MODEL. The dense connection replaces `y + h` with a learned
    `W [y; h] + b`, whose default start is a random mix. Initialising `W = [I; I]`, `b = 0` and leaving the layer's gain
    at one makes the first step compute exactly the baseline's residual stream; training then decides whether to leave
    that solution. The parameter count, the graph and the export are identical, which is what makes a comparison against
    the random-start run a statement about the start rather than about the architecture.
    """
    touched = 0
    for layer in model.layers:
        if not layer.name.startswith("dproj"):
            continue
        weights = layer.get_weights()
        if not weights:
            continue
        kernel = weights[0]
        if kernel.ndim != 4:
            raise SystemExit(f"{layer.name}: kernel {kernel.shape} is not a 1x1 projection")
        channels = kernel.shape[3]
        inputs = kernel.shape[2]
        if inputs % channels != 0 or inputs // channels < 2:
            raise SystemExit(f"{layer.name}: kernel {kernel.shape} does not start with at least two C-blocks")
        # The visible list is [y, block] followed by optional extras (recent blocks, the entry plane); the first two
        # blocks are the ones a plain residual adds, so they get the identity and everything else starts at zero --
        # at step zero the block then computes exactly `y + h`.
        fresh = np.zeros_like(kernel)
        eye = np.eye(channels, dtype=kernel.dtype)
        fresh[0, 0, :channels, :] = eye
        fresh[0, 0, channels:2 * channels, :] = eye
        rest = list(weights[1:])
        if rest:
            rest[0] = np.zeros_like(rest[0])
        layer.set_weights([fresh] + rest)
        touched += 1
    if not touched:
        raise SystemExit("--dense-skip-init sum found no dproj layers; is --dense-skip or --dense-skip-entry set?")
    print(f"dense-skip init: {touched} projection(s) set to the plain sum (first two C-blocks identity, rest zero, b=0)", flush=True)
    return model


def build(width=D3.NOF_SUBCARRIERS, blocks=18, qm=8, aux_heads=True, c_hid=64, residual=True,
          reporting_heads=True, low_rank=0, smooth_k=0,
          dtype="float32", fold_scale=True, scale_init=1.0, llr_linear=False, dense=False,
          dense_bottleneck=0, fuse_relu=False,
          layout="folded", in_channels=D3.NOF_CHANNELS_SPATIAL, cond=False,
          dilations=DILATIONS, ksize=3, groups=1, noise_to_llr=False, ce_aux=False, llr_post=False,
          cst_head=False, sym_aux=False, mlp_expand=1, se=False, se_ratio=8, se_squeeze="global",
          dense_skip=False, dense_skip_entry=False,
          dense_skip_depth=1, recurrent_blocks=6, recurrent_loops=0):
    """The contract's graph: the plane in, the reporting heads out.

    `residual` and `dtype` are the two lessons the refiner paid for (`model_network_design`
    sections 38.3 and 42):

    * a plain `y = block(y)` stack collapses geometrically with depth (0.044 -> 0.005 -> 0.0003
      over the first four blocks), every gradient past the collapse is exactly zero, and training
      stalls at "no better than predicting nothing". Measured again on THIS task by the smoke run
      in the design document's section 12.9: the loss fell to 1.277, the mean LLR to 1.1 and the
      uncoded BER stayed at 0.498, which is chance. A residual block with a LayerScale avoids the
      collapse, and BatchNorm would too but costs far more on the ANE;
    * training in fp16 stalls; the deployed artifact is fp16 either way, because the conversion
      chooses that, so the graph dtype here is a training decision only.
    """
    keras_dtype = tf.float32 if dtype == "float32" else tf.float16
    # ★ LAYER 2 IS A SPATIAL-LAYOUT CONSTRUCTION. The folded layout has its own trunk loop (a different builder with
    # its own head shapes), and teaching only one of the two would make `--recurrent-loops` silently inert on the
    # other -- the failure mode this project has paid for twice (the `--dense-blocks` and `--dense-skip-entry` guards).
    if recurrent_loops < 0:
        raise ValueError("--recurrent-loops must be >= 0")
    if recurrent_loops > 0 and layout == "folded":
        raise ValueError("--recurrent-loops is implemented for --layout spatial only")
    if (not residual) and (dense_skip or dense_skip_entry or dense_skip_depth > 1):
        raise ValueError("--dense-skip needs the residual stream: --no-residual leaves no running state to mix")
    if (not residual) and layout != "folded":
        raise ValueError("--no-residual is implemented for --layout folded only: the spatial trunk always adds")

    def finish(graph):
        """Marks the CONTRACT the graph follows, for the export's metadata declaration (design section 19.102).

        A conditioned bundle and a per-modulation 256QAM bundle have the same main-head width, so the bundle has
        to SAY which one it is; an attribute here is what lets the export write that down.
        """
        graph._depth3_cond = bool(cond)
        return graph

    # The MODULATION-CONDITIONED model (design section 19.102): one bundle for all four modulations, with the
    # Qm as an INPUT (four one-hot channels appended to the plane) and a main head whose stride is the widest
    # modulation, so a reception reads `symbol * COND_STRIDE + bit` for its own bits and ignores the rest.
    # The conditioning channels are APPENDED BY THE DATASET (see Batches.sample), because only the sample knows
    # its own Qm -- so `in_channels` here is already the data's channel count and must not be widened again. The
    # build()/data check in main() is what caught the first version of this: it refused 64 against 68.
    head_qm = D3.COND_STRIDE if cond else qm
    # THE ALLOCATION MASK AS THE DATA CARRIES IT: one channel of the model's own input plane. `--se-squeeze alloc2`
    # hands it to the squeeze, `alloc` does not (see `MaskedGlobalAverage`).
    mask_channel = D3.CH_ALLOCATION if layout == "folded" else D3.SP_ALLOCATION
    if layout != "folded":
        # Time is a spatial axis here, so the 3x3 kernel mixes frequency AND symbols. `in_channels`
        # is the packing the data carries: 12 for the contract's spatial plane, 8 for the R4.4
        # diagnostic arm that isolated the locality.
        inp = tf.keras.Input(shape=(width, NOF_SYMBOLS, in_channels), batch_size=None,
                             dtype=keras_dtype, name="x")
        # A DENSE LOCAL AVERAGE OVER ONE COHERENCE BANDWIDTH. The trunk's receptive field is built from dilations,
        # so its long-range taps are SPARSE: it can see 127 subcarriers but it cannot compute a dense 63-tap average,
        # which is the operation an MMSE channel estimator performs inside one coherence bandwidth (measured 150-300
        # subcarriers, section 8). This branch adds exactly that: one depthwise convolution along frequency whose
        # kernel starts as a boxcar of the coherence-bandwidth scale and is then learned. It is initialised to
        # 1/k so the model begins at the physical prior rather than at noise, and it stays inside the network --
        # nothing classical is bolted on.
        # The model's input stays the keras Input; the branch only feeds a WIDER tensor to the entry projection.
        # Reassigning `inp` instead made Keras wrap the concatenation as the model input and drop the branch from the
        # graph (the model then had a 32-channel input and no smoothing layer at all) -- it looked like the flag was
        # ignored.
        src = inp
        if smooth_k > 0:
            # The allocation mask is the spatial plane's own channel; the smoothing must not average across its edge.
            sm, _ = MaskedSmooth(smooth_k, dtype=keras_dtype, name="smooth_ms")(src)
            src = tf.keras.layers.Concatenate(dtype=keras_dtype, name="smooth_cat")([src, sm])
            in_channels = 2 * in_channels
        y = tf.keras.layers.Conv2D(c_hid, 1, dtype=keras_dtype, name="entry_1x1")(src)
        y = tf.keras.layers.ReLU(dtype=keras_dtype, name="entry_relu")(y)
        # ★ THE RAW FEATURES MUST BE KEPT IF ANY BLOCK IS MEANT TO SEE THEM AGAIN. `y` is overwritten once per
        # block (eighteen times for the standard c32/18 trunk); without this handle the entry plane (the received
        # signal plus the Qm conditioning, before any nonlinearity) would be reachable only through the compression
        # of every projection in between.
        y_entry = y
        # ★ VISIBILITY DEPTH (architecture_levers section 47). `y` carries the whole history, but compressed by every
        # projection on the way; keeping the last few raw block outputs gives them an undiluted path into the next
        # blocks. `--dense-skip-depth 1` is the plain C (state + own output), 2 adds the previous block's output, and
        # so on. The list is bounded by the depth, so memory does not grow with the block count.
        recent = []
        if recurrent_loops > 0:
            # ★ LAYER 2: PERIODIC UNROLLED RECURRENT TRUNK. One shared super-block of `recurrent_blocks` residual
            # blocks is called `recurrent_loops` times, so the effective depth is their product while the parameter
            # count is that of the super-block alone. The stage layers are created ONCE and called K times; Keras keeps
            # one weight tensor per layer, which is what makes the deployment graph carry one copy of the stage rather
            # than K. The only per-iteration parameters are the K StepBias vectors below.
            #
            # WHY THIS IS NOT AN RNN LAYER: an RNN would make the loop a single op whose input shape the ANE cannot see
            # through. This loop is a PYTHON loop over the same layer objects, so the exported graph is a plain
            # feed-forward chain of B*K convolutions -- static shapes all the way down, which is the ANE's requirement.
            #
            # THE ENTRY PLANE IS IN EVERY BLOCK'S VISIBLE SET. The baseline's `--dense-skip-entry` made the raw entry
            # features reachable from every block; a recurrent stage would otherwise lose them after the first
            # iteration, because each loop overwrites the state. Requiring the flag is what keeps the contract of this
            # layer honest instead of approximating it.
            if not dense or dense_bottleneck > 0:
                raise ValueError("--recurrent-loops needs --dense-blocks and no --dense-bottleneck")
            if (mlp_expand != 1) or (not residual) or (not fold_scale):
                raise ValueError("--recurrent-loops needs the plain FoldedScaleConv block "
                                 "(mlp-expand 1, residual and fold-scale on)")
            if not dense_skip_entry:
                raise ValueError("--recurrent-loops needs --dense-skip-entry: the entry plane is part of every "
                                 "block's visible set (Layer 2's contract)")
            stage = []
            for i in range(recurrent_blocks):
                dilation = dilations[i % len(dilations)]
                cv = tf.keras.layers.Conv2D(c_hid, ksize, padding="same", groups=groups,
                                            dilation_rate=(dilation, 1), dtype=keras_dtype,
                                            activation="relu" if fuse_relu else None,
                                            name=f"cv{i}_{ksize}x{ksize}_d{dilation}")
                relu_a = None if fuse_relu else tf.keras.layers.ReLU(dtype=keras_dtype, name=f"relu{i}")
                pw = FoldedScaleConv(c_hid, initial_gain=scale_init, rank=low_rank,
                                     dtype=keras_dtype, name=f"pw{i}_1x1")
                relu_b = tf.keras.layers.ReLU(dtype=keras_dtype, name=f"relu{i}b")
                se_layers = None
                if se:
                    squeeze = (MaskedGlobalAverageOnPlane(mask_channel, dtype=keras_dtype, name=f"se{i}_gap")
                               if se_squeeze == "alloc2" else
                               MaskedGlobalAverage(dtype=keras_dtype, name=f"se{i}_gap")
                               if se_squeeze == "alloc" else
                               tf.keras.layers.GlobalAveragePooling2D(dtype=keras_dtype, name=f"se{i}_gap"))
                    se_layers = (
                        squeeze,
                        tf.keras.layers.Dense(max(4, c_hid // se_ratio), activation="relu",
                                              dtype=keras_dtype, name=f"se{i}_fc1"),
                        tf.keras.layers.Dense(c_hid, activation="sigmoid", dtype=keras_dtype,
                                              name=f"se{i}_fc2"),
                        tf.keras.layers.Reshape((1, 1, c_hid), dtype=keras_dtype, name=f"se{i}_gate"),
                        ChannelGate(dtype=keras_dtype, name=f"se{i}_scale"))
                dcat = tf.keras.layers.Concatenate(dtype=keras_dtype, name=f"dcat{i}")
                dproj = FoldedScaleConv(c_hid, initial_gain=1.0, rank=low_rank,
                                        dtype=keras_dtype, name=f"dproj{i}_1x1")
                stage.append((cv, relu_a, pw, relu_b, se_layers, dcat, dproj))
            steps = [StepBias(c_hid, dtype=keras_dtype, name=f"stepbias{k}")
                     for k in range(recurrent_loops)]
            for k in range(recurrent_loops):
                for (cv, relu_a, pw, relu_b, se_layers, dcat, dproj) in stage:
                    block = cv(y)
                    if relu_a is not None:
                        block = relu_a(block)
                    block = pw(block)
                    block = relu_b(block)
                    if se_layers is not None:
                        gap, fc1, fc2, gate, scale = se_layers
                        z = gap([block, inp]) if se_squeeze == "alloc2" else gap(block)
                        z = fc1(z)
                        z = fc2(z)
                        z = gate(z)
                        block = scale([block, z])
                    pair = dcat([y, block, y_entry])
                    y = dproj(pair)
                # ★ STEP-BIAS: the only per-iteration parameter. Zero-initialised, so iteration k=0 is exactly the
                # shared stage and training decides how much depth-specific offset each later pass needs.
                y = steps[k](y)
        for i in range(0 if recurrent_loops > 0 else blocks):
            dilation = dilations[i % len(dilations)]
            # THE BLOCK TYPE HAS TO BE HONOURED ON THIS PATH TOO. The spatial layout has its own trunk
            # builder, and it used to hard-code a depthwise 3x3: `--dense-blocks` and
            # `--dense-bottleneck` were silently ignored whenever `--layout spatial` was in force,
            # which is the layout every deployment bundle uses. Two runs that differed only in that
            # flag therefore trained the same architecture, and the difference between their scores
            # was the trainer's own version drift rather than the block (measured 2026-11-06:
            # 26,185 parameters whether or not the flag was set, against 190,750 expected for dense).
            if dense_bottleneck > 0:
                narrow = max(8, c_hid // dense_bottleneck)
                block = tf.keras.layers.Conv2D(narrow, 1, dtype=keras_dtype,
                                               name=f"sq{i}_1x1")(y)
                block = tf.keras.layers.ReLU(dtype=keras_dtype, name=f"relu{i}a")(block)
                block = tf.keras.layers.Conv2D(narrow, ksize, padding="same",
                                               dilation_rate=(dilation, 1), dtype=keras_dtype,
                                               activation="relu" if fuse_relu else None,
                                               name=f"cv{i}_{ksize}x{ksize}_d{dilation}")(block)
            elif dense:
                # THE KERNEL IS A LEVER, NOT A CONSTRAINT (architecture_levers L2): k=5 widens the
                # spatial mixing reach from 3 to 5 at 25/9 the weights of a k=3 depthwise, and on the
                # ANE a k=5 depthwise measured 219-229 us. Depthwise uses it too, so the two recipes
                # can be compared with everything else held fixed.
                # GROUPS IS THE DIAL BETWEEN DEPTHWISE AND DENSE (architecture_levers L3): g channels per
                # group means g=C is depthwise and g=1 is the dense 3x3 that bought +18.6%. The kernel side
                # stays a separate knob so the two levers can be measured independently.
                block = tf.keras.layers.Conv2D(c_hid, ksize, padding="same", groups=groups,
                                               dilation_rate=(dilation, 1), dtype=keras_dtype,
                                               activation="relu" if fuse_relu else None,
                                               name=f"cv{i}_{ksize}x{ksize}_d{dilation}")(y)
            else:
                block = tf.keras.layers.DepthwiseConv2D(
                    ksize, padding="same", dilation_rate=(dilation, 1), dtype=keras_dtype,
                    activation="relu" if fuse_relu else None,
                    name=f"dw{i}_{ksize}x{ksize}_d{dilation}")(y)
            if not fuse_relu:
                block = tf.keras.layers.ReLU(dtype=keras_dtype, name=f"relu{i}")(block)
            if mlp_expand != 1:
                # ★ THE DENSE LEVER, PUSHED FURTHER: an expand-project MLP in place of the single 1x1.
                # The one lever with a large measured effect is full channel mixing (+18.6% for dense over
                # depthwise), and the block currently mixes ONCE per residual. A 1x1 to ratio*C, a ReLU, and a
                # 1x1 back mix twice, at the same position, so the spatial receptive field is untouched --
                # which is the part that every dilation/kernel experiment already showed does not help.
                # A RATIO BELOW 1 IS A BOTTLENECK, NOT AN ERROR. `> 1` silently ignored `--mlp-expand 0.25`, which is
                # the one setting that separates "more channels" from "one more nonlinearity": a C -> C/4 -> C pair
                # uses FEWER parameters than the plain 1x1 while still adding a second linear layer and its
                # activation. The width is floored at 4 so a small ratio stays a real layer.
                wide = max(4, int(round(c_hid * mlp_expand)))
                block = FoldedScaleConv(wide, initial_gain=scale_init, rank=low_rank,
                                        dtype=keras_dtype, name=f"pw{i}a_1x1")(block)
                block = tf.keras.layers.ReLU(dtype=keras_dtype, name=f"pw{i}a_relu")(block)
                block = FoldedScaleConv(c_hid, initial_gain=scale_init, rank=low_rank,
                                        dtype=keras_dtype, name=f"pw{i}b_1x1")(block)
            else:
                block = FoldedScaleConv(c_hid, initial_gain=scale_init, rank=low_rank,
                                        dtype=keras_dtype, name=f"pw{i}_1x1")(block)
            block = tf.keras.layers.ReLU(dtype=keras_dtype, name=f"relu{i}b")(block)
            if se:
                # ★ LEVER B: CHANNEL ATTENTION, NOT MORE MIXING. Lever A mixes the channels twice per block; this
                # instead lets the block re-weight its own channels from a global summary. It is orthogonal to A
                # (which is why they can stack), and it costs about two hundred parameters and no extra MACs per
                # element, so it cannot move the 500 us budget. `--se-squeeze` decides what the squeeze reads, the
                # excite is a two-layer bottleneck, and the gate multiplies the block's output.
                if se_squeeze == "alloc2":
                    z = MaskedGlobalAverageOnPlane(mask_channel, dtype=keras_dtype,
                                                   name=f"se{i}_gap")([block, inp])
                elif se_squeeze == "alloc":
                    z = MaskedGlobalAverage(dtype=keras_dtype, name=f"se{i}_gap")(block)
                else:
                    z = tf.keras.layers.GlobalAveragePooling2D(dtype=keras_dtype, name=f"se{i}_gap")(block)
                z = tf.keras.layers.Dense(max(4, c_hid // se_ratio), activation="relu",
                                          dtype=keras_dtype, name=f"se{i}_fc1")(z)
                z = tf.keras.layers.Dense(c_hid, activation="sigmoid", dtype=keras_dtype, name=f"se{i}_fc2")(z)
                z = tf.keras.layers.Reshape((1, 1, c_hid), dtype=keras_dtype, name=f"se{i}_gate")(z)
                block = ChannelGate(dtype=keras_dtype, name=f"se{i}_scale")([block, z])
            if dense_skip or dense_skip_entry:
                # ★ LEVER C: A DENSE CROSS-BLOCK CONNECTION INSTEAD OF A RESIDUAL. The block's output is
                # concatenated with the running state and a 1x1 projects the pair back to c_hid, so every later
                # block sees the earlier features directly rather than through a sum. That is the DenseNet idea
                # without unbounded growth: the projection keeps the trunk at c_hid channels, at the cost of one
                # 1x1 of 2*c_hid -> c_hid per block. Levers A and B change what a block computes; this changes
                # what a block can see.
                # ★ LEVER C, WITH THE ENTRY PLANE IN THE SET OF THINGS A BLOCK CAN SEE. Three tensors instead of
                # two: the running state, the block's own output, and `y_entry` -- the ENTRY-PLANE features after
                # entry_1x1 and its ReLU, not the raw received signal. The projection is 1.0-gain
                # and full rank, so how much of each is used is learned, not fixed -- the measurement on the plain
                # C model showed the model putting 38% of the weight norm on the running state.
                visible = [y, block] + recent
                if dense_skip_entry:
                    visible = visible + [y_entry]
                pair = tf.keras.layers.Concatenate(dtype=keras_dtype, name=f"dcat{i}")(visible)
                # THE PROJECTION MUST NOT SHRINK THE STATE. With the trunk's residual gain (0.03) it would scale
                # every block's output by thirty and the state would decay to zero over the trunk's depth (eighteen
                # blocks at the default) -- the first smoke run sat at chance loss (0.693) exactly because of that.
                # Unit gain keeps the magnitude, which is what a path-through projection has to do.
                y = FoldedScaleConv(c_hid, initial_gain=1.0, rank=low_rank,
                                    dtype=keras_dtype, name=f"dproj{i}_1x1")(pair)
                recent = (recent + [block])[-(max(1, int(dense_skip_depth)) - 1):] if dense_skip_depth > 1 else []
            else:
                y = tf.keras.layers.Add(name=f"add{i}", dtype=keras_dtype)([y, block])
        # The heads keep the CONTRACT's channel counts (14*Qm, 14, 28, 1) whatever the trunk's
        # internal layout is. The seam binds them by name and the engine checks them by channel
        # count, so a layout that renamed them would be a contract change rather than a choice
        # inside the network. Only the spatial axes differ, and every one of them is flattened back
        # to the contract's `[width, channels]` before the head leaves the model.
        # ★ L6: THE NOISE HEAD BECOMES AN INPUT OF THE DEMAPPER INSTEAD OF ONLY A SIDE OUTPUT.
        # The screen of 2026-11-15 showed the head separates errors at FIXED |LLR| (8.2% -> 30.2% across its
        # quintiles inside the low-confidence band), so it carries per-RE information the LLR magnitude does not.
        # Feeding it back costs one input channel (+head_qm weights) and no structure: the demapper can then
        # sharpen exactly the REs it knows are noisy.
        llr_src = y
        if noise_to_llr:
            nz = tf.keras.layers.Activation("tanh", dtype=keras_dtype, name="post_eq_noise")(
                tf.keras.layers.Conv2D(1, 1, dtype=keras_dtype, name="noise_1x1")(y))
            llr_src = tf.keras.layers.Concatenate(dtype=keras_dtype, name="llr_with_noise")([y, nz])
        if cst_head:
            # ★ LEVER A: A CONSTELLATION-AWARE HEAD, IN ITS HONEST FORM.
            # The exact max-log demapper needs the symbol posterior of the modulation IN USE, and a single conditioned
            # graph cannot express that: the contract's channel order for 256QAM is (I0..I3,Q0..Q3) while QPSK's two
            # bits are (I,Q), i.e. channels 0 and 4 of the same head. A static graph cannot permute channels per
            # sample, so an exact posterior head would need one graph per modulation or a contract change.
            #
            # What is expressible, and what this builds, is the ANALYTIC LINEAR TERM of the demapper:
            #     LLR_k ~= 4 * s_dim / sigma^2      (s_dim = the soft symbol's I or Q component)
            # followed by a learned residual that supplies everything the linear term cannot (the per-bit offsets of
            # the inner PAM levels, and the per-bit sign patterns). The prior is what the classical chain gets for
            # free; the residual keeps the capacity the current head already has.
            s_i = tf.keras.layers.Conv2D(1, 1, dtype=keras_dtype, name="cst_si")(llr_src)
            s_q = tf.keras.layers.Conv2D(1, 1, dtype=keras_dtype, name="cst_sq")(llr_src)
            log_s2 = tf.keras.layers.Conv2D(1, 1, dtype=keras_dtype, name="cst_ls2",
                                            kernel_initializer="zeros", bias_initializer="zeros")(llr_src)
            # THE EXPONENT IS BOUNDED BY THE ACTIVATION, NOT BY A CLIP. A Lambda cannot be deserialized at export
            # time and a Rescaling layer puts a float32 constant next to a float16 tensor (coremltools refuses the
            # mixed dtype), so tanh bounds the log-variance and the analytic term divides by its exponential. The
            # head starts at exactly sigma^2 = 1 (`cst_ls2` is zero-initialised), i.e. as the plain linear demapper,
            # and moves away only if the data asks for it.
            log_s2 = tf.keras.layers.Activation("tanh", dtype=keras_dtype, name="cst_clip")(log_s2)
            sigma2 = tf.keras.layers.Activation("exponential", dtype=keras_dtype, name="cst_s2")(log_s2)
            si_llr = 4.0 * s_i / sigma2
            sq_llr = 4.0 * s_q / sigma2
            half = head_qm // 2
            analytic = tf.keras.layers.Concatenate(dtype=keras_dtype, name="cst_base")(
                [si_llr] * half + [sq_llr] * (head_qm - half))
            residual = tf.keras.layers.Conv2D(head_qm, 1, dtype=keras_dtype, name="cst_res")(llr_src)
            llr = tf.keras.layers.Add(dtype=keras_dtype, name="cst_add")([analytic, residual])
        else:
            llr = tf.keras.layers.Conv2D(head_qm, 1, dtype=keras_dtype, name="llr_1x1")(llr_src)
        if llr_post:
            # ★ LEVER B: A RESIDUAL FILTER ON THE LLR PLANE. Everything tried so far acted on the trunk's features;
            # this acts on the ANSWER -- a depthwise 3-tap along the subcarrier axis plus a 1x1 that mixes the bits of
            # one symbol position, added back to the logits. About a hundred parameters at the stride-8 head (3 per
            # channel plus the 8x8 mixing 1x1), and it is deliberately applied BEFORE the bounding activation so the
            # deployed contract's range still holds.
            #
            # WHY IT COULD HELP. The residual encoder and the demapper see the channel through the trunk, but the
            # LLR field itself is spatially correlated (a faded subcarrier takes its neighbours with it) and nothing
            # in the current head can exploit that: each LLR is computed from its own position only.
            res = llr
            post = tf.keras.layers.DepthwiseConv2D((3, 1), padding="same", dtype=keras_dtype,
                                                   name="llrp_dw")(res)
            post = tf.keras.layers.Conv2D(head_qm, 1, dtype=keras_dtype, name="llrp_pw")(post)
            llr = tf.keras.layers.Add(dtype=keras_dtype, name="llrp_add")([res, post])
        llr = tf.keras.layers.Activation("linear" if llr_linear else "tanh", dtype=keras_dtype,
                                         name="llr")(llr)
        # [batch, width, symbols, qm] -> [batch, width, symbols * qm]: the contract's channel order,
        # symbol major and bit fastest, which is what the label plane already holds.
        outputs = {"llr": tf.keras.layers.Reshape((width, NOF_SYMBOLS * head_qm), name="llr_flat")(llr)}
        if aux_heads:
            if noise_to_llr:
                # Already built above and wired into the demapper; here it only needs its output head.
                noise = nz
            else:
                noise = tf.keras.layers.Activation("tanh", dtype=keras_dtype, name="post_eq_noise")(
                    tf.keras.layers.Conv2D(1, 1, dtype=keras_dtype, name="noise_1x1")(y))
            outputs["post_eq_noise"] = tf.keras.layers.Reshape((width, NOF_SYMBOLS),
                                                               name="noise_flat")(noise)
            # THE REPORTING HEADS ARE OPTIONAL (design section 22.2). There are TWO head-construction sites in
            # this function, one per layout, and guarding only the spatial one left the flag silently inert --
            # which is how a run asked for two heads produced a bundle with four.
            if ce_aux and not reporting_heads:
                # ★ TRAINING-ONLY CHANNEL HEAD (lever: CE refinement). It predicts the channel itself (Re/Im) and is
                # supervised by the corpus's true H, which forces the trunk to carry an explicit channel estimate.
                # It is deliberately named `ce_res_*` rather than `ch_est*`: the exporter decides what to ship by
                # looking for `ch_est`/`dmrs_noise` LAYER names, so this head stays out of the deployed graph while
                # the trainer still finds it under the `ch_est` output key and applies the nmse term.
                ce = tf.keras.layers.Activation("linear", dtype=keras_dtype, name="ce_res")(
                    tf.keras.layers.Conv2D(2, 1, dtype=keras_dtype, name="ce_res_1x1")(y))
                outputs["ch_est"] = tf.keras.layers.Reshape((width, 2 * NOF_SYMBOLS),
                                                            name="ce_res_flat")(ce)
            if sym_aux:
                # ★ LEVER D: A SYMBOL-LEVEL AUXILIARY TASK, training only. The head regresses the transmitted QAM
                # symbol (I/Q) at each data RE while the trunk is also learning the bit LLRs. The point is the
                # objective, not the head: predicting symbols forces the trunk to keep a per-RE constellation
                # estimate, which the bit-wise BCE alone does not require. The head is named `sym_aux_*` so the
                # exporter drops it (it is not one of the contract's heads) and the bundle is unchanged.
                sym = tf.keras.layers.Activation("linear", dtype=keras_dtype, name="sym_aux")(
                    tf.keras.layers.Conv2D(2, 1, dtype=keras_dtype, name="sym_aux_1x1")(y))
                outputs["sym_est"] = tf.keras.layers.Reshape((width, 2 * NOF_SYMBOLS),
                                                             name="sym_aux_flat")(sym)
            if reporting_heads:
                # Linear for the channel: it must reach deep fades as well as peaks.
                ch_est = tf.keras.layers.Activation("linear", dtype=keras_dtype, name="ch_est")(
                    tf.keras.layers.Conv2D(2, 1, dtype=keras_dtype, name="ch_est_1x1")(y))
                outputs["ch_est"] = tf.keras.layers.Reshape((width, 2 * NOF_SYMBOLS),
                                                            name="ch_est_flat")(ch_est)
                pooled = tf.keras.layers.GlobalAveragePooling2D(keepdims=True, dtype=keras_dtype,
                                                                name="dmrs_pool")(y)
                outputs["dmrs_noise"] = tf.keras.layers.Activation(
                    "tanh", dtype=keras_dtype, name="dmrs_noise")(
                        tf.keras.layers.Conv2D(1, 1, dtype=keras_dtype, name="dmrs_noise_1x1")(pooled))
        return finish(tf.keras.Model(inp, outputs))

    inp = tf.keras.Input(shape=(width, 1, in_channels), batch_size=None, dtype=keras_dtype,
                         name="x")
    y = inp
    if int(inp.shape[-1]) != c_hid:
        # The residual adds need matching widths, and the folded plane carries 64 channels -- 68 once the
        # four Qm-conditioning planes are appended -- whatever the trunk uses. One projection at the entry
        # is cheaper than a skip projection per block.
        y = tf.keras.layers.Conv2D(c_hid, 1, dtype=keras_dtype, name="entry_1x1")(y)
        y = tf.keras.layers.ReLU(dtype=keras_dtype, name="entry_relu")(y)
    # ★ THE ENTRY PLANE, KEPT THE WAY THE SPATIAL BUILDER KEEPS IT: the entry projection's output, which is what
    # `--dense-skip-entry` hands to every block (not the raw plane). Identical names in both builders, because
    # `trunk_flags_from_source` recovers the flags from layer names alone.
    y_entry = y
    # The block outputs the dense connection can also see, newest last. Empty unless `--dense-skip-depth` asks for more
    # than the block's own output.
    recent = []

    def attention(i, block):
        """Reweights a block's output channels from a squeeze, or returns it unchanged when `--se` is off.

        The squeeze is a global average over the whole window, or `MaskedGlobalAverage` with `--se-squeeze alloc`;
        the excite is a two-layer bottleneck and `ChannelGate` multiplies the block's output by its gate.
        """
        if not se:
            return block
        if se_squeeze == "alloc2":
            z = MaskedGlobalAverageOnPlane(mask_channel, dtype=keras_dtype,
                                           name=f"se{i}_gap")([block, inp])
        elif se_squeeze == "alloc":
            z = MaskedGlobalAverage(dtype=keras_dtype, name=f"se{i}_gap")(block)
        else:
            z = tf.keras.layers.GlobalAveragePooling2D(dtype=keras_dtype, name=f"se{i}_gap")(block)
        z = tf.keras.layers.Dense(max(4, c_hid // se_ratio), activation="relu",
                                  dtype=keras_dtype, name=f"se{i}_fc1")(z)
        z = tf.keras.layers.Dense(c_hid, activation="sigmoid", dtype=keras_dtype, name=f"se{i}_fc2")(z)
        z = tf.keras.layers.Reshape((1, 1, c_hid), dtype=keras_dtype, name=f"se{i}_gate")(z)
        return ChannelGate(dtype=keras_dtype, name=f"se{i}_scale")([block, z])

    def combine(i, state, block):
        """Puts a block's output into the running state: the learned cross-block projection, or the residual sum.

        The visible set is the state, the block's own output, the recent block outputs (newest last) and, with
        `--dense-skip-entry`, the entry plane. The projection keeps the trunk at `c_hid` channels, so the graph does not
        widen with the depth. Its gain is one: the block gain of `scale_init` would shrink the state by that factor per
        block and leave nothing of it after a whole trunk.
        """
        if not (dense_skip or dense_skip_entry):
            return tf.keras.layers.Add(name=f"add{i}", dtype=keras_dtype)([state, block])
        visible = [state, block] + recent
        if dense_skip_entry:
            visible = visible + [y_entry]
        pair = tf.keras.layers.Concatenate(dtype=keras_dtype, name=f"dcat{i}")(visible)
        if dense_skip_depth > 1:
            recent[:] = (recent + [block])[-(int(dense_skip_depth) - 1):]
        return FoldedScaleConv(c_hid, initial_gain=1.0, rank=low_rank,
                               dtype=keras_dtype, name=f"dproj{i}_1x1")(pair)

    for i in range(blocks):
        dilation = dilations[i % len(dilations)]
        # A DEPTHWISE 3x3 mixes frequency within each channel; a dense one mixes channels and
        # frequency together, which is far more expressive per layer. `model_network_design` 25.3
        # measured that a dense 3x3 computes 5.7 times the FLOPs for the SAME latency on this
        # engine, so the depthwise choice was buying an arithmetic-intensity saving the ANE did not
        # need, at the cost of exactly the per-position capacity the diagnosis points at.
        if dense_bottleneck > 0:
            # BOTTLENECK DENSE. A full dense 3x3 mixes all channels with all channels at 9*C*C
            # weights per block, which is 6 to 7 times the depthwise trunk for a c32 model and 7
            # times for a c128 one. The squeeze below runs the spatial operator on c_hid/narrow
            # channels and the block's existing 1x1 expands back, so the joint space-and-channel
            # mixing that depthwise cannot express is kept while the weights grow only as C*C/narrow.
            # At narrow=2 this is about 2.5 times the depthwise block; at narrow=4 it is cheaper
            # than it, because the depthwise 3x3 carries 9*C against the squeeze's C*C/narrow.
            narrow = max(8, c_hid // dense_bottleneck)
            block = tf.keras.layers.Conv2D(narrow, 1, dtype=keras_dtype,
                                           name=f"sq{i}_1x1")(y)
            block = tf.keras.layers.ReLU(dtype=keras_dtype, name=f"relu{i}a")(block)
            block = tf.keras.layers.Conv2D(narrow, ksize, padding="same", dilation_rate=(dilation, 1),
                                           dtype=keras_dtype, name=f"cv{i}_{ksize}x{ksize}_d{dilation}")(block)
        elif dense:
            block = tf.keras.layers.Conv2D(c_hid, ksize, padding="same", dilation_rate=(dilation, 1),
                                           dtype=keras_dtype, name=f"cv{i}_{ksize}x{ksize}_d{dilation}")(y)
        else:
            block = tf.keras.layers.DepthwiseConv2D(
                3, padding="same", dilation_rate=(dilation, 1), dtype=keras_dtype,
                activation="relu" if fuse_relu else None,
                name=f"dw{i}_3x3_d{dilation}")(y)
        if not fuse_relu:
            block = tf.keras.layers.ReLU(dtype=keras_dtype, name=f"relu{i}")(block)
        if residual and fold_scale:
            block = FoldedScaleConv(c_hid, initial_gain=scale_init, rank=low_rank,
                                    dtype=keras_dtype, name=f"pw{i}_1x1")(block)
            block = tf.keras.layers.ReLU(dtype=keras_dtype, name=f"relu{i}b")(block)
            y = combine(i, y, attention(i, block))
        else:
            block = tf.keras.layers.Conv2D(c_hid, 1, dtype=keras_dtype, name=f"pw{i}_1x1")(block)
            block = tf.keras.layers.ReLU(dtype=keras_dtype, name=f"relu{i}b")(block)
            block = attention(i, block)
            if residual:
                block = Scale(initial=scale_init, name=f"scale{i}", dtype=keras_dtype)(block)
                y = combine(i, y, block)
            else:
                y = block

    # The main head's bound. `tanh` keeps the output inside +-1 with no clipping branch, but its
    # gradient vanishes exactly where a confident bit lives: at 42 dB the correct LLR is far beyond
    # the scale, so every well-classified bit sits in the flat region and stops teaching the trunk.
    # Section 4.2 lists a clamp as the second allowed form of the same bound, and a linear head with
    # an explicit clamp keeps the gradient everywhere the output is not already clipped.
    # THE HEADS LEAVE THE FOLDED GRAPH AS THE CONTRACT'S TWO-DIMENSIONAL PLANE, under the same names the spatial
    # heads use. The exporter keeps the outputs called `*_flat` and drops everything else as training-only, so a head
    # left in the folded (width, 1, C) form is dropped and the artifact ends up with no llr head at all. The values
    # are the same; the reshape only removes the singleton symbol axis.
    llr_head = tf.keras.layers.Conv2D(NOF_SYMBOLS * head_qm, 1, dtype=keras_dtype, name="llr_1x1")(y)
    llr = tf.keras.layers.Activation(
        "linear" if llr_linear else "tanh", dtype=keras_dtype, name="llr")(llr_head)
    outputs = {"llr": tf.keras.layers.Reshape((width, NOF_SYMBOLS * head_qm), name="llr_flat")(llr)}
    if aux_heads:
        noise = tf.keras.layers.Activation(
            "tanh", dtype=keras_dtype, name="post_eq_noise")(
                tf.keras.layers.Conv2D(NOF_SYMBOLS, 1, dtype=keras_dtype, name="noise_1x1")(y))
        outputs["post_eq_noise"] = tf.keras.layers.Reshape((width, NOF_SYMBOLS), name="noise_flat")(noise)
        # THE TWO REPORTING HEADS ARE OPTIONAL (design section 22.2): once the shared measurement layer reports
        # RSRP, EPRE and the SINR, a bundle that also carries them spends capacity on a second job and trades one
        # against the other -- the trade that cost the r7 bundle its mid-band accuracy (section 19.264). The noise
        # head above is not one of those two: it is always in when `aux_heads` is (--no-aux removes it,
        # --no-reporting-heads does not), because it is what scales the logits into the LLRs the chain quantises.
        if reporting_heads:
            # Linear for the channel: it must reach deep fades as well as peaks.
            ch_est = tf.keras.layers.Activation(
                "linear", dtype=keras_dtype, name="ch_est")(
                    tf.keras.layers.Conv2D(2 * NOF_SYMBOLS, 1, dtype=keras_dtype, name="ch_est_1x1")(y))
            outputs["ch_est"] = tf.keras.layers.Reshape((width, 2 * NOF_SYMBOLS), name="ch_est_flat")(ch_est)
            # The fourth head is one scalar for the whole slot, so the trunk is averaged over frequency
            # first. The contract lists it as its own output because `memo_07` R4 needs the DM-RS domain
            # noise variance, which the classical kernel can no longer measure once the estimate is the
            # network's own: the residual it would measure has no noise left in it.
            pooled = tf.keras.layers.GlobalAveragePooling2D(keepdims=True, dtype=keras_dtype,
                                                            name="dmrs_pool")(y)
            outputs["dmrs_noise"] = tf.keras.layers.Activation(
                "tanh", dtype=keras_dtype, name="dmrs_noise")(
                    tf.keras.layers.Conv2D(1, 1, dtype=keras_dtype, name="dmrs_noise_1x1")(pooled))
    return finish(tf.keras.Model(inp, outputs))


class _GeometryCache:
    """The bounded, thread-safe home of the per-allocation constants (see `Batches`).

    RETIRE ONE ENTRY AT A TIME; NEVER CLEAR THE TABLE. The previous form called `clear()` on reaching the cap,
    so the sample that overflowed it discarded every other geometry as well and the next samples all missed --
    a burst of misses exactly when the loader could least afford one, and on a corpus with more allocations
    than the cap (fifty-one widths times three DM-RS patterns is already a hundred and fifty-three) it could
    repeat indefinitely. Retirement is FIFO, which needs no bookkeeping per hit and therefore no lock on the hot
    path; the cap is a count, so the worst-case footprint (about 340 KB an entry) is the same as before.

    READS ARE LOCK-FREE, MISSES ARE SERIALISED. `dict.get` is atomic under the GIL, so `sample()` on six loader
    threads never blocks on a hit. On a miss the lock covers the build as well as the insert: two threads that
    want the same new geometry then do the work once instead of twice, and the eviction decision cannot see a
    table that another thread is inserting into. The records are immutable and their arrays are marked read-only
    before publication, so a reader that receives one cannot be affected by a later eviction.
    """

    def __init__(self, max_entries):
        self._entries = {}
        self._max_entries = max(1, int(max_entries))
        self._lock = threading.Lock()

    def __len__(self):
        return len(self._entries)

    def get_or_build(self, key, build):
        """The record for `key`, building it under the lock on a miss."""
        hit = self._entries.get(key)
        if hit is not None:
            return hit
        with self._lock:
            hit = self._entries.get(key)
            if hit is not None:
                return hit
            value = build()
            while len(self._entries) >= self._max_entries:
                # The oldest insertion is the first key a plain dict yields; popping it is O(1).
                self._entries.pop(next(iter(self._entries)))
            self._entries[key] = value
            return value


class ConcatArray:
    """Two or more memory-mapped arrays read as one, without copying a byte.

    WHY IT EXISTS. A base corpus plus a small targeted supplement is the normal shape of a training set
    (720k base + a few thousand rows that fix one cell). Materialising the union would rewrite the whole
    86 GB dataset for a 2% addition. The batch loader only needs `len`, `shape`, `dtype` and
    `array[i]`, so a thin index translation over the per-directory mappings is enough -- and a sample
    costs the same read either way.

    Only integer indexing is offered: a slice would have to copy, and a caller that wants one should
    concatenate explicitly instead of getting a quiet 86 GB materialisation.
    """

    def __init__(self, arrays):
        self._arrays = list(arrays)
        self._cuts = np.cumsum([0] + [len(a) for a in self._arrays])
        self.shape = (int(self._cuts[-1]),) + tuple(self._arrays[0].shape[1:])
        self.dtype = self._arrays[0].dtype
        self.ndim = len(self.shape)
        self.nbytes = sum(int(a.nbytes) for a in self._arrays)

    def __len__(self):
        return self.shape[0]

    def __getitem__(self, index):
        if not isinstance(index, (int, np.integer)):
            raise TypeError("ConcatArray supports integer indexing only")
        i = int(index)
        if i < 0:
            i += len(self)
        if not 0 <= i < len(self):
            raise IndexError(i)
        part = int(np.searchsorted(self._cuts, i, side="right") - 1)
        return self._arrays[part][i - int(self._cuts[part])]


def open_dataset_paths(path):
    """Split a `--train`/`--val` value into dataset paths.

    A comma separates several datasets ("base,extra"); a single path keeps working unchanged, which is
    what every existing command line does.
    """
    if isinstance(path, (list, tuple)):
        return [str(p) for p in path]
    return [part for part in str(path).split(",") if part]


class Batches:
    """Builds training tensors from a dataset file, on the fly.

    The label planes are derived per sample from the stored coded bits and masks instead of being
    stored, so the file stays small and the mapping from bits to channels has exactly one
    implementation (`depth3.label_plane`).

    WHAT IS CACHED AND WHAT IS NOT. Everything a sample allocates falls into two classes. The PER-ALLOCATION
    constants -- the data-RE index walk, the BCE validity mask, the channel-target mask, the symbol-target
    mask -- depend only on (allocation, DM-RS pattern, modulation, control layout), of which a whole corpus
    holds a handful, and they were being rebuilt for every sample: the 256QAM validity mask alone is
    612 x 112 floats, so a 51-PRB sample paid a 274 KB zero-fill and a 14-slice copy for a mask that never
    changed. Those are cached (`_geometry`). The LABEL PLANE is not, because it is a function of the coded
    bits and therefore genuinely per sample.

    THE CACHE IS SHARED BY THE LOADER THREADS (`--workers N`) AND OWNS ITS OWN LOCK (`_GeometryCache`). Hits are
    lock-free (`dict.get` is atomic under the GIL) and misses build under the lock, so two threads never pay for
    the same geometry twice and eviction cannot race an insert. Eviction retires the OLDEST entry instead of
    clearing the table, and every array is marked read-only before it is published, so a caller that tries to
    write through a shared mask fails loudly instead of corrupting every later batch. The one piece of state that
    is *not* shared is the shuffle order: `self.rng` is only touched by `epoch()` on the consumer's thread.
    """

    ARRAYS = ("X", "H", "bits", "nof_bits", "alloc_first_prb", "alloc_nof_prb", "dmrs_bitmap",
              "qm", "sigma2_over_r2", "snr_nominal", "tb_bits", "nof_tb_bits", "rnti", "n_id",
              "rv")
    # The control payload a reception multiplexed on the shared channel, if the file carries it.
    # A dataset built before those fields existed has no control information in its element map,
    # and `uci_of` then returns the empty layout, which is the same map.
    UCI_ARRAYS = ("uci_nof_harq_ack", "uci_ack_re", "uci_ack_rvd_re", "uci_csi1_re")
    # The geometry cache holds one entry per distinct (allocation, DM-RS pattern, modulation, control
    # layout), each about 340 KB because the BCE mask is the whole 612 x 112 plane. Sixty-four is ~22 MB, and
    # it is a COUNT, not a byte budget, precisely because the entries are all the same size. Past the cap the
    # OLDEST entry is retired (`_GeometryCache`), never the table: dropping it all at once turned one overflow
    # into a burst of misses across every geometry the run had just been using.
    GEOMETRY_ENTRIES = 64
    # THE PER-ALLOCATION CONSTANTS, as one record. Kept as plain attributes so a reader can see exactly what
    # the cache holds: the walk, the three masks, and the lists the contract functions take.
    _Geometry = collections.namedtuple(
        "_Geometry", "alloc dmrs modulation uci sub_re sym_re llr_weights ch_weights sym_weights "
                     "allocated")

    def __init__(self, path, modulation, max_samples=0, seed=0, snr_min=None, snr_max=None, cond=False,
                 target="coded", layout="folded", prb_min=None, prb_max=None, qm_filter=None):
        # THREE FORMS, ONE MEANING. A path that is a directory holds one `.npy` per array and is opened
        # memory-mapped, so the dataset is limited by disk rather than by RAM; `convert_npz_to_mmap.py`
        # writes that form. A path that is a file is the original compressed archive. A comma-separated
        # list of directories is opened as ONE union (`_open_union`, no copy).
        #
        # WHY THE ARCHIVE IS READ EAGERLY. `.npz` is a ZIP container: nothing inside it can be
        # memory-mapped even when the members are stored uncompressed, because `np.load` goes through
        # `zipfile` and needs the whole member in memory. Reading it once and keeping it is cheaper
        # than decompressing a 200 MB array on every sample, which is what per-sample access would do.
        paths = open_dataset_paths(path)
        if len(paths) > 1:
            self._open_union(paths)
        elif os.path.isdir(path):
            def load(name):
                return np.load(os.path.join(path, name + ".npy"), mmap_mode="r")
            self.data = {name: load(name) for name in self.ARRAYS}
            uci_path = os.path.join(path, self.UCI_ARRAYS[0] + ".npy")
            self.uci = ({name: load(name) for name in self.UCI_ARRAYS}
                        if os.path.exists(uci_path) else None)
            self.mmap = True
        else:
            archive = np.load(path, allow_pickle=True)
            self.data = {name: archive[name] for name in self.ARRAYS}
            self.uci = ({name: archive[name] for name in self.UCI_ARRAYS}
                        if self.UCI_ARRAYS[0] in archive.files else None)
            self.mmap = False
        self.modulation = modulation
        self.qm = D3.BITS_PER_SYMBOL[modulation]
        # THE METADATA COLUMNS ARE LOADED, THE PLANES STAY MAPPED. `alloc_first_prb`, `dmrs_bitmap`, `qm`,
        # `nof_bits`, `sigma2_over_r2` and the rest are one number per sample: a few hundred kilobytes for a
        # corpus of a hundred thousand. Read through the mapping they cost a page fault each, at a random
        # offset, several times per sample and twice more per decoded sample; read once into RAM they cost
        # nothing. `X`, `H`, `bits` and `tb_bits` stay mapped -- those are the arrays whose size is the reason
        # the mapping exists. The values are the same bytes either way.
        self._load_small_columns()
        # A CONDITIONED dataset feeds one model that serves every modulation: the samples carry their own Qm (the
        # file already does), the label plane uses the stride-8 layout, and the Qm is appended as a one-hot.
        self.cond = cond
        # "coded" trains against the transmitted bits, which is the contract's task. "genie" trains
        # against the hard decisions a receiver with the TRUE channel would make, which needs only a
        # per-resource-element division and a constellation decision and no interpolation across
        # frequency. The difference between the two isolates where the network stalls.
        self.target = target
        self.layout = layout
        self.n = len(self.data["X"])
        # Keep only the requested SNR range. The label of a low-SNR resource element is decided by
        # the noise, not by the input, so a model cannot fit it however long it trains; restricting
        # the range is how the pipeline is checked against an answer that IS reachable.
        self.order = np.arange(self.n)
        nominal = self.data["snr_nominal"]
        keep = np.ones(self.n, dtype=bool)
        if snr_min is not None:
            keep &= nominal >= snr_min
        if snr_max is not None:
            keep &= nominal <= snr_max
        # ★ THE WIDTH AXIS OF THE MACRO-MoE. A deterministic expert is trained on a slice of the allocation-width
        # distribution, so the slice has to be expressible on the dataset side; doing it here (rather than by
        # materialising seven copies of the 22 GB corpus) keeps one source of truth for what "narrow" means. The
        # bounds are inclusive PRB counts and are the SAME numbers the C++ scheduler routes on (`alloc_nof_prb`).
        if prb_min is not None:
            keep &= self.data["alloc_nof_prb"] >= prb_min
        if prb_max is not None:
            keep &= self.data["alloc_nof_prb"] <= prb_max
        # ★ THE MODULATION AXIS OF A MACRO-EXPERT. `qm_filter` is a list of bits-per-symbol values (2/4/6/8); the
        # dataset already carries `qm` per sample, so a 256QAM-only expert needs no second copy of the 22 GB corpus.
        # This is the training-side twin of the receiver's per-modulation slot (`--expert_phy.pusch_receiver_model_*`).
        if qm_filter:
            keep &= np.isin(self.data["qm"], np.asarray(qm_filter))
        self.order = self.order[keep]
        self.n = int(self.order.size)
        if max_samples:
            self.n = min(self.n, max_samples)
        self.order = self.order[:self.n]
        self.rng = np.random.default_rng(seed)
        # The per-allocation constants (see `_geometry`). Per instance, because `cond` changes what the
        # validity mask is and the training and validation sets are separate files.
        self._geometry_cache = _GeometryCache(self.GEOMETRY_ENTRIES)

    def _open_union(self, paths):
        """Open several dataset directories as one (see `ConcatArray`).

        The one-dimensional columns are concatenated once: they are a few megabytes in total and the
        SNR/PRB/Qm filters read them as plain arrays. `X`, `H`, `bits` and `tb_bits` stay mapped.
        """
        per_path = []
        for one in paths:
            if not os.path.isdir(one):
                raise SystemExit(f"with several datasets every path must be a .npy directory, got {one}")
            per_path.append({name: np.load(os.path.join(one, name + ".npy"), mmap_mode="r")
                             for name in self.ARRAYS})
        self.data = {}
        for name in self.ARRAYS:
            columns = [d[name] for d in per_path]
            if columns[0].ndim == 1 and columns[0].nbytes <= 32 * 1024 * 1024:
                self.data[name] = np.concatenate([np.asarray(c) for c in columns])
            else:
                self.data[name] = ConcatArray(columns)
        uci_paths = [os.path.join(one, self.UCI_ARRAYS[0] + ".npy") for one in paths]
        if all(os.path.exists(u) for u in uci_paths):
            self.uci = {}
            for name in self.UCI_ARRAYS:
                columns = [np.load(os.path.join(one, name + ".npy"), mmap_mode="r") for one in paths]
                self.uci[name] = (np.concatenate([np.asarray(c) for c in columns])
                                  if columns[0].nbytes <= 32 * 1024 * 1024 else ConcatArray(columns))
        else:
            self.uci = None
        self.mmap = True

    def _load_small_columns(self):
        """Copy every one-dimensional column into RAM, leaving the per-sample planes mapped.

        Only the memory-mapped form needs this, and only for the columns whose whole point is to be read at a
        random index: `X` is 612 x 64 floats a sample and stays on disk. The size guard is there so a dataset
        with an unexpectedly long one-dimensional array cannot be silently pulled into memory.
        """
        if not self.mmap:
            return
        for table in (self.data, self.uci or {}):
            for name, column in list(table.items()):
                if getattr(column, "ndim", 0) == 1 and column.nbytes <= 32 * 1024 * 1024:
                    table[name] = np.array(column)

    def allocation_of(self, index):
        first_prb = int(self.data["alloc_first_prb"][index])
        return list(range(first_prb, first_prb + int(self.data["alloc_nof_prb"][index])))

    def dmrs_symbols_of(self, index):
        bitmap = int(self.data["dmrs_bitmap"][index])
        return [s for s in range(NOF_SYMBOLS) if (bitmap >> s) & 1]

    def modulation_of(self, index):
        return _MODULATION_OF_QM[int(self.data["qm"][index])]

    def uci_of(self, index):
        """The control payload of one sample, or None when its element map holds no control."""
        if self.uci is None:
            return None
        layout = UCI.UciLayout(int(self.uci["uci_nof_harq_ack"][index]),
                               int(self.uci["uci_ack_re"][index]),
                               int(self.uci["uci_ack_rvd_re"][index]),
                               int(self.uci["uci_csi1_re"][index]))
        return None if layout.is_empty else layout

    def plane_channels(self):
        """Input channels `sample()` puts in `x`, WITHOUT building a sample.

        `main` needs this one number to check that `--layout` agrees with the file, and it used to read it off
        `train.sample(0)`: unpack the bits, build the label plane, the masks and the noise target, take the last
        dimension, throw all of it away. The first epoch then built the same sample again. The number is a
        property of the LAYOUT and of the file's own plane width, so it is read from the shapes instead, and it
        is the same number the old call returned for every layout: the folded plane keeps the file's channel
        count, `respaciate` always produces `NOF_CHANNELS_SPATIAL`, and `unfold_plane` always produces eight.
        """
        if self.layout == "probe8":
            return 8
        if self.layout == "spatial":
            return D3.NOF_CHANNELS_SPATIAL
        return int(self.data["X"].shape[-1])

    def _geometry_key(self, index):
        """A hashable summary of the inputs every cached constant depends on.

        (allocation, DM-RS pattern, modulation, control layout) and nothing else. The bit sequence is
        deliberately absent: the label plane depends on it, which is exactly why the label plane is the one
        array that is not cached.
        """
        key = (int(self.data["alloc_first_prb"][index]), int(self.data["alloc_nof_prb"][index]),
               int(self.data["dmrs_bitmap"][index]), int(self.data["qm"][index]))
        if self.uci is None:
            return key + (None,)
        return key + (int(self.uci["uci_nof_harq_ack"][index]), int(self.uci["uci_ack_re"][index]),
                      int(self.uci["uci_ack_rvd_re"][index]), int(self.uci["uci_csi1_re"][index]))

    def _geometry(self, index):
        """The per-allocation constants for `index`, built once per combination (see the class docstring)."""
        return self._geometry_cache.get_or_build(self._geometry_key(index),
                                                 lambda: self._build_geometry(index))

    def _build_geometry(self, index):
        """Build (and freeze) one `_Geometry` record. Called by `_GeometryCache` on a miss, under its lock."""
        alloc = self.allocation_of(index)
        dmrs_symbols = self.dmrs_symbols_of(index)
        modulation = self.modulation_of(index)
        uci = self.uci_of(index)
        sub_re, sym_re = D3.data_re_indices(alloc, dmrs_symbols, uci)
        llr_weights = (D3.loss_weights_cond(alloc, dmrs_symbols, modulation, uci) if self.cond
                       else D3.loss_weights(alloc, dmrs_symbols, modulation, uci))
        allocated = D3.allocated_subcarriers(alloc)
        ch_weights = np.zeros((D3.NOF_SUBCARRIERS, NOF_SYMBOLS), dtype=np.float32)
        ch_weights[np.flatnonzero(allocated), :] = 1.0
        sym_weights = np.zeros((D3.NOF_SUBCARRIERS, NOF_SYMBOLS), dtype=np.float32)
        sym_weights[sub_re, sym_re] = 1.0
        record = self._Geometry(alloc, dmrs_symbols, modulation, uci, sub_re, sym_re, llr_weights,
                                ch_weights, sym_weights, allocated)
        # FROZEN BEFORE PUBLICATION. A reader can hold this record while another thread evicts the key, and a
        # write through a shared mask would then be invisible to the next sample: refusing the write keeps the
        # failure local and loud instead.
        for array in (sub_re, sym_re, llr_weights, ch_weights, sym_weights, allocated):
            array.flags.writeable = False
        return record

    def sample(self, index):
        data = self.data
        geometry = self._geometry(index)
        alloc = geometry.alloc
        dmrs_symbols = geometry.dmrs
        modulation = geometry.modulation
        uci = geometry.uci
        # `count=` INSTEAD OF UNPACK-AND-SLICE. The stored column is as wide as the widest reception in the
        # file, so a narrow allocation was unpacking up to tens of kilobytes of padding and then slicing it
        # off -- on the files whose bit plane is a fixed width, that is most of the work. The first `nof_bits`
        # bits are the same bits either way.
        bits = np.unpackbits(data["bits"][index], count=int(data["nof_bits"][index]))

        # NO COPY OF A PLANE THAT IS ONLY READ. `asarray(dtype=float32)` returns the mapped array itself when
        # the file is already float32, and every consumer (`respaciate`, `unfold_plane`, `unpack_input`,
        # `np.concatenate`) only reads it; the old `astype` copied 39 KB per sample to guarantee that.
        plane = np.asarray(data["X"][index], dtype=np.float32)
        # THE SAME EXPRESSION THE ORIGINAL USED, WITHOUT ITS TWO REDUNDANT COPIES: `1j * H[..., 1]` is already
        # the complex64 array the sum needs, so `asarray` on the two components is enough to pin the dtype.
        h = data["H"][index]
        channel = (np.asarray(h[:, :, 0], dtype=np.float32)
                   + 1j * np.asarray(h[:, :, 1], dtype=np.float32))
        # THE SYMBOL LABEL. `bits` are the transmitted bits in data-RE order, so `modulate` turns them into the
        # transmitted QAM symbol per RE; both come from the same CRC-OK transport block the bit plane uses.
        sub_re, sym_re = geometry.sub_re, geometry.sym_re
        # THE SAME SYMBOLS, COMPUTED OVER THE WHOLE BLOCK. `DL.modulate` loops over every symbol in Python -- 52% of
        # the per-sample time, and it holds the GIL, which is why six loader threads measured slower than one. The
        # NumPy version is verified equal to the reference (fast_label.verify_agreement).
        sym = FL.modulate(bits, D3.BITS_PER_SYMBOL[modulation])
        sym_plane = np.zeros((D3.NOF_SUBCARRIERS, NOF_SYMBOLS, 2), dtype=np.float32)
        sym_plane[sub_re, sym_re, 0] = sym.real
        sym_plane[sub_re, sym_re, 1] = sym.imag
        sym_weights = geometry.sym_weights
        label = (D3.label_plane_cond(bits, alloc, dmrs_symbols, modulation, uci) if self.cond
                 else D3.label_plane(bits, alloc, dmrs_symbols, modulation, uci))
        if self.target == "genie":
            label = genie_labels(plane, channel, alloc, dmrs_symbols, modulation, cond=self.cond,
                                 uci=uci)
        llr_weights = geometry.llr_weights
        # The channel head is only constrained where the allocation is, and the target is already
        # divided by the reference amplitude, which is what the head produces.
        ch_weights = geometry.ch_weights

        sigma2_norm = float(data["sigma2_over_r2"][index])
        with np.errstate(divide="ignore", invalid="ignore"):
            noise_target = L.noise_shape_target(sigma2_norm / (np.abs(channel) ** 2 + 1e-30))
        noise_weights = (ch_weights > 0) & noise_target[1]

        if self.layout == "spatial":
            # The contract's current input: the symbol axis is spatial, so the 3x3 mixes time.
            plane_in = D3.respaciate(plane)
        elif self.layout == "probe8":
            plane_in = unfold_plane(plane, alloc, dmrs_symbols)
        else:
            plane_in = plane[:, None, :]
        if self.cond:
            # The Qm CONDITIONS the model as four constant channels: the trunk and the reporting heads are
            # shared across modulations, so the network has to be told which one this reception is (design
            # section 19.102). Appending them here keeps every existing dataset usable unchanged.
            one_hot = D3.qm_one_hot(D3.BITS_PER_SYMBOL[modulation])
            plane_in = np.concatenate(
                [plane_in, np.broadcast_to(one_hot, plane_in.shape[:-1] + (one_hot.size,))], axis=-1)
        return {
            "index": index,
            "x": plane_in,
            "llr_shape": label,
            "llr_weights": llr_weights,
            "ch": np.stack([channel.real, channel.imag], axis=-1),
            "ch_weights": ch_weights,
            "noise": noise_target[0],
            "noise_weights": noise_weights.astype(np.float32),
            "sym": sym_plane,
            "sym_weights": sym_weights,
            "sigma2_over_r2": np.float32(sigma2_norm),
            # The DM-RS domain noise variance is the same scalar the post-equalization head is
            # derived from, so its target is the same `log10` shape of it, computed on the scalar
            # rather than per resource element.
            "dmrs_noise": np.float32(L.noise_shape_target(np.asarray([sigma2_norm]))[0][0]),
            "snr": float(data["snr_nominal"][index]),
            # THE ALLOCATION WIDTH, for the second axis of the loss weight. One small int per sample; the array it comes
            # from is already resident (it is one of the per-sample metadata columns loaded once), so this costs a cast.
            "alloc_nof_prb": int(data["alloc_nof_prb"][index]),
            # The modulation NAME, so the loss can look up that modulation's measured decoder threshold. It is the same
            # variable the one-hot conditioning and the LLR scale were built from two lines above.
            "modulation": modulation,
            # The scale is model-external per the contract and is PER MODULATION (design section 19.102): a
            # conditioned batch holds several modulations at once, so the loss cannot use one number for all of
            # them -- QPSK's limit is 24 and the others' is 20, and a batch scaled with the wrong one trains the
            # head against the wrong quantiser.
            "scale": np.float32(D3.RANGE_LIMIT_FLOAT[modulation]),
        }

    def fast_forward(self, epochs):
        """Advance the shuffle to the order an uninterrupted run would have after `epochs` epochs.

        `epoch()` reshuffles `self.order` once per call and the generator is seeded once, in `__init__`; replaying
        that many draws regenerates the epoch's permutation exactly. A resumed run needs this because the order is
        state: the generator's own state is in `resume.json` and checked against this replay.
        """
        for _ in range(int(epochs)):
            self.rng.shuffle(self.order)

    def rng_state(self):
        """The shuffle generator's state, as the JSON-serialisable dict `resume.json` records."""
        return self.rng.bit_generator.state

    def epoch(self, batch_size, workers=0, prefetch=0):
        """Yield batches for one epoch, reshuffling first.

        `workers` builds the next `prefetch` batches in a thread pool while the accelerator consumes the current one.
        The per-sample work -- unpacking the bit sequence, building the label plane, the loss weights and the noise
        target -- is numpy and therefore releases the GIL, so threads genuinely overlap it with the device. Measured
        on the RTX 3060 box, the card sat at 47 percent utilisation with this loop serial, which is what this exists
        to fix (design section 19.367(d)).

        THE ORDER OF THE BATCHES IS THE SERIAL ORDER, WHATEVER THE WORKERS DO. The pool only looks ahead; the
        generator still yields the batches in the order `self.order` was shuffled into, so a run with workers
        computes exactly the sequence of updates it would have computed without them, and the epoch's numbers
        cannot depend on the thread count.
        """
        self.rng.shuffle(self.order)
        # THE INDICES LEAVE NUMPY HERE, ONCE PER BATCH. `self.order` is an int64 array, so the old form paid an
        # `int()` conversion per sample and handed `sample()` a numpy scalar; `tolist()` does the same widening in
        # C for the whole slice. The values are identical (they are the same integers), and `sample()`'s contract
        # is unchanged -- it takes whatever a Python list of indices contains.
        def build(start):
            return [self.sample(i) for i in self.order[start:start + batch_size].tolist()]

        if workers <= 0:
            for start in range(0, self.n, batch_size):
                yield build(start)
            return

        starts = list(range(0, self.n, batch_size))
        # `ahead` IS AT LEAST THE WORKER COUNT. A `--prefetch 1` next to six workers used to keep exactly one
        # batch in flight, so five of the six threads were never given anything to do; the window cannot be
        # narrower than the pool that fills it.
        ahead = max(prefetch, workers, 1)
        with ThreadPoolExecutor(max_workers=min(workers, max(len(starts), 1))) as pool:
            pending = collections.deque()
            for start in starts[:ahead]:
                pending.append(pool.submit(build, start))
            for index, start in enumerate(starts):
                batch = pending.popleft().result()
                nxt = index + ahead
                if nxt < len(starts):
                    pending.append(pool.submit(build, starts[nxt]))
                yield batch




def stack(samples, key):
    """One batch's `key` as a float32 array.

    IT IS ONE ALLOCATION AND ONE PASS WHEN THE DTYPE ALREADY MATCHES. Every array a sample builds is float32, and
    `astype` copies by default, so the old form stacked and then allocated again to convert a dtype that was
    already correct -- nineteen megabytes a batch at batch 16 for the seven targets this recipe reads. The dtype
    is now checked once on the stacked result instead of being converted blindly, and the per-sample fetch is
    `operator.itemgetter`, which does the dictionary lookup in C instead of running a Python `LOAD_SUBSCR` per
    element. Both are pure host-side savings; the returned array is the same array either way.
    """
    stacked = np.stack(list(map(operator.itemgetter(key), samples)))
    if stacked.dtype == np.float32:
        return stacked
    return stacked.astype(np.float32, copy=False)


def threshold_weights(samples, weight, sigma, center=None, width_weight=0.0, width_max=8):
    """The per-sample factor of `--snr-weight`: large near the decoder threshold, one everywhere else.

    A reception is delivered or lost as a whole block around that threshold, so the samples whose distance to it is
    small are the ones that switch delivered bits; the ones far from it teach the same lesson whatever the model
    does. The window is in `snr_nominal`, the variable the datasets carry, and the threshold is that modulation's
    own measured 50% crossing (`THR_QM`). `center` overrides the centre for 256QAM only, as its flag documents.

    VECTORISED, AND ARITHMETICALLY THE SAME AS THE LOOP IT REPLACED. That loop looked up a dict and called `np.exp`
    once per sample, in Python floats; this evaluates the same expression over the batch in float64 and casts into
    the same float32 output, so the values are identical. The batch is eight samples, so this is not where an epoch
    is won -- but it is host time sitting between two device steps, and removing it is free.
    """
    if weight <= 0.0 and width_weight <= 0.0:
        return np.ones(len(samples), dtype=np.float32)
    sigma = max(1e-3, float(sigma))
    modulations = np.asarray([str(sample["modulation"]) for sample in samples])
    snr = np.asarray([float(sample["snr"]) for sample in samples], dtype=np.float64)
    threshold = np.asarray([THR_QM.get(str(mod), np.nan) for mod in modulations], dtype=np.float64)
    if center is not None:
        threshold = np.where(modulations == "256QAM", float(center), threshold)
    out = np.ones(len(samples), dtype=np.float32)
    if weight <= 0.0:
        # A width-only run must not build the SNR window: its factor is exactly one, and skipping the per-sample
        # modulation and SNR gather keeps the arithmetic identical to the unweighted case.
        return _width_factor(samples, width_weight, width_max, out)
    known = np.isfinite(threshold)
    if known.any():
        # An unknown modulation keeps its weight of one: the distance to a threshold that does not exist is not
        # something to scale a reception by, which is what the original's `continue` said.
        distance = (snr[known] - threshold[known]) / sigma
        out[known] = 1.0 + weight * np.exp(-distance * distance)
    return _width_factor(samples, width_weight, width_max, out)


def _width_factor(samples, width_weight, width_max, base):
    """The second axis of the loss weight: how NARROW the allocation is.

    WHY WIDTH AND NOT ANOTHER SNR TERM. The whole-leg attribution puts the model's remaining losses on the narrowest
    allocations: every one of the 118 units it lost in the census was 256QAM at three or eight PRBs (section 49), and a
    narrow allocation is where the channel estimate has the fewest subcarriers to average over. Raising the weight of
    those samples asks the optimiser for accuracy where the delivered bits are actually being lost, instead of on the
    wide allocations that already decode.

    A STEP RATHER THAN A RAMP, because the census is a step: the losses do not fade out between eight and nine PRBs, the
    bins are `<= 3`, `<= 8`, `<= 24` and `> 24` and the first two carry them. `width_max` is therefore a bin edge, not a
    centre. The factor multiplies the SNR factor when both are on, so the two selections intersect rather than average.
    """
    if width_weight <= 0.0:
        return base
    width = np.asarray([float(sample["alloc_nof_prb"]) for sample in samples], dtype=np.float64)
    return base * (1.0 + width_weight * (width <= float(width_max))).astype(np.float32)


def decode_metrics(llr, labels, weights):
    """Uncoded bit error rate and mean |LLR| on the labelled entries.

    The uncoded rate is the honest early signal that the network learned the mapping: it tends to
    zero as the LLRs become right, and it sits at 0.5 while they are noise. Coded BLER through the
    real LDPC decoder is the acceptance criterion, and it needs the chain, not this metric.
    """
    hard = np.sign(llr)
    labelled = weights > 0
    errors = np.mean((hard[labelled] > 0) != (labels[labelled] > 0.5)) if labelled.any() else np.nan
    return float(errors), float(np.mean(np.abs(llr[labelled]))) if labelled.any() else np.nan


def unfold_plane(plane, alloc, dmrs_symbols):
    """Rearrange the contract's plane into a layout whose TIME axis is a spatial axis.

    The contract folds the fourteen symbols into the channel axis, so a 3x3 kernel can only mix
    frequency; every per-symbol relation has to be learned by 1x1 channel mixing. This layout gives
    each symbol its own spatial slice instead, with eight channels each:

        [Re(y), Im(y), DM-RS mask, allocation, DC, Re(LS), Im(LS), reserved]

    The allocation and DC channels are properties of the subcarrier and are broadcast over symbols,
    and the metadata scalars are dropped: they are derivable from the masks, and this arm exists to
    test the locality, not to be a deployment candidate.
    """
    unfolded = np.zeros((plane.shape[0], NOF_SYMBOLS, 8), dtype=np.float32)
    for symbol in range(NOF_SYMBOLS):
        unfolded[:, symbol, 0] = plane[:, 2 * symbol]
        unfolded[:, symbol, 1] = plane[:, 2 * symbol + 1]
        unfolded[:, symbol, 2] = plane[:, 28 + symbol]
        unfolded[:, symbol, 3] = plane[:, 50]
        unfolded[:, symbol, 4] = plane[:, 51]
    for slot, symbol in enumerate(sorted(dmrs_symbols)[:D3.NOF_LS_SLOTS]):
        unfolded[:, symbol, 5] = plane[:, 42 + 2 * slot]
        unfolded[:, symbol, 6] = plane[:, 43 + 2 * slot]
    return unfolded


_CONSTELLATIONS = {}
_CONSTELLATION_LOCK = threading.Lock()


def _constellation(qm):
    """`(points, labels)` for one modulation, built once per process and frozen before publication.

    `eval_depth3` imports THIS module, so the import has to stay inside the call rather than at module level;
    the cache therefore lives here, keyed by the modulation, and is guarded because the loader may call
    `genie_labels` from several threads. The two arrays are shared by every thread that labels a genie batch, so
    they are marked read-only exactly as the geometry records are: `genie_labels` only reads them, and a stray
    write would otherwise retarget every later sample's labels.
    """
    hit = _CONSTELLATIONS.get(int(qm))
    if hit is not None:
        return hit
    import eval_depth3 as E
    with _CONSTELLATION_LOCK:
        hit = _CONSTELLATIONS.get(int(qm))
        if hit is None:
            points, labels = E.constellation(int(qm))
            points.flags.writeable = False
            labels.flags.writeable = False
            hit = (points, labels)
            _CONSTELLATIONS[int(qm)] = hit
    return hit


def genie_labels(plane, channel, alloc, dmrs_symbols, modulation, cond=False, uci=None):
    """The bits a receiver with the TRUE channel would decide, in the contract's label layout.

    Equalize each data resource element by the true channel, take the nearest constellation point
    and read its bits off. Nothing here needs information from another resource element, so a model
    that cannot fit THIS is blocked by its per-position capacity rather than by interpolation across
    frequency; a model that fits it but not the coded bits is blocked by the estimation step.
    """
    qm = D3.BITS_PER_SYMBOL[modulation]
    # THE CONSTELLATION IS CACHED PER MODULATION, UNDER A LOCK. The previous form cached it in a function
    # attribute and checked only `hasattr`, which is wrong twice over: a conditioned dataset mixes the four
    # modulations in one batch, so after the first sample every QPSK reception would have been labelled against
    # the 256QAM constellation (a wrong target, silently), and the lazy write is not safe under the loader's
    # thread pool. `E.constellation` is pure, so the lock is held only around a dictionary lookup and a build.
    points, labels = _constellation(qm)
    grid = D3.unpack_input(plane, alloc, dmrs_symbols, 1)["grid"]
    subcarriers, symbols = D3.data_re_indices(alloc, dmrs_symbols, uci)
    equalized = grid[symbols, subcarriers] / channel[subcarriers, symbols]
    nearest = np.argmin(np.abs(equalized[:, None] - points[None, :]), axis=1)
    bits = labels[nearest].reshape(-1)
    # The layout follows the MODEL's, not the modulation's: a conditioned head strides by COND_STRIDE for every
    # reception, so a genie target scattered with the per-modulation stride would put the bits in channels the
    # head does not label -- and the loss would quietly train on a plane whose non-zero entries moved.
    stride = D3.COND_STRIDE if cond else qm
    plane_out = np.zeros((D3.NOF_SUBCARRIERS, D3.NOF_SYMBOLS * stride), dtype=np.float32)
    resource_element = np.arange(bits.size) // qm
    bit_index = np.arange(bits.size) % qm
    plane_out[subcarriers[resource_element], symbols[resource_element] * stride + bit_index] = 1.0 - bits
    return plane_out


def rename_outputs(mlmodel, qm, keras_names):
    """Rename a converted model's outputs to the contract's names.

    The TensorFlow frontend names the outputs `Identity`, `Identity_1`, ... and loses the Keras
    layer names, while the contract binds them BY NAME. Renaming the spec is what makes the
    artifact self-describing, and it is checked downstream: `depth3_engine_check` refuses a bundle
    whose heads are not named `llr`, `post_eq_noise`, `ch_est` and `dmrs_noise`.

    The heads are identified by the ORDER OF THE KERAS MODEL'S OWN OUTPUT NAMES, which the caller
    passes in, and each one's shape is then CHECKED against the contract. Two simpler rules were
    tried and both are wrong. Matching by channel count alone assumes the counts are unique: the LLR
    head carries `14 * Qm` channels and the channel head `2 * 14`, so at QPSK both are 28 and the
    map collapses from four entries to three -- which surfaced as "the model has 4 outputs, the
    contract has 3" and refused the export, while at 16QAM (56), 64QAM (84) and 256QAM (112) the
    counts differ and the bug stayed hidden. Matching by a hardcoded order assumes the frontend
    emits the heads in the sequence they were built, and it does not: `Identity_1` turned out to
    carry one channel, which is the DM-RS noise head. Taking the names from the model removes both
    assumptions, and checking every shape keeps a mismatch detectable rather than silently bound to
    the wrong head -- binding the channel estimate to the LLR head would produce a receiver that
    decodes garbage from an artifact that looks correct.
    """
    import coremltools as ct
    spec = mlmodel.get_spec()
    # The Keras names the heads are known by, and the shape each must have in the contract. `llr` is
    # per resource element (14 * Qm), the channel estimate is complex (2 * 14), and the two noise
    # heads carry one value per symbol and one for the whole slot.
    contract = {"llr_flat": ("llr", NOF_SYMBOLS * qm), "noise_flat": ("post_eq_noise", NOF_SYMBOLS),
                "ch_est_flat": ("ch_est", 2 * NOF_SYMBOLS), "dmrs_noise": ("dmrs_noise", 1)}
    actual = list(spec.description.output)
    # A SUBSET OF THE CONTRACT'S HEADS IS A VALID ARTIFACT (design section 22.2). The engine binds whatever the model
    # declares, and a bundle trained without the two reporting heads is exactly what the shared measurement layer made
    # possible; requiring all four here refused the export of the very artifact depth4 was built for.
    if len(actual) != len(keras_names):
        raise ValueError(f"the model has {len(actual)} outputs and the caller named {len(keras_names)}")
    if len(actual) > len(contract):
        raise ValueError(f"the model has {len(actual)} outputs, the contract has at most {len(contract)}")
    unknown = [k for k in keras_names if k not in contract]
    if unknown:
        raise ValueError(f"the model's outputs {unknown} are not one of the contract's heads")
    missing_required = [n for k, (n, _c) in contract.items() if k not in keras_names and n == "llr"]
    if missing_required:
        raise ValueError("the model has no llr head: without it there is nothing to decode")
    for output, keras_name in zip(actual, keras_names):
        name, channels = contract.get(keras_name, (None, None))
        if name is None:
            raise ValueError(f"the model's output {keras_name} is not one of the contract's heads")
        got = output.type.multiArrayType.shape[-1]
        if got != channels:
            raise ValueError(f"output {output.name} ({keras_name}) carries {got} channels where the "
                             f"contract's {name} head has {channels}")
        ct.utils.rename_feature(spec, output.name, name)
    return ct.models.MLModel(spec, weights_dir=mlmodel.weights_dir)


def export_deployment(model, qm, path, cond=False, snr_range=None, sinr_cal=None):
    """Convert a TRAINED model to the fp16 deployment graph, with the contract's output names.

    The conversion decides the deployment precision, which is why training runs in fp32: the
    artifact is fp16 either way. The heads are renamed because the TensorFlow frontend emits
    `Identity`, `Identity_1`, ... and drops the Keras layer names, while the contract binds them BY
    NAME; `depth3_engine_check` refuses a bundle whose heads are not named `llr`, `post_eq_noise`,
    `ch_est` and `dmrs_noise`, and a bundle exported before training would carry random weights and
    still pass every shape check.
    """
    import coremltools as ct
    # ★ TRAINING-ONLY HEADS ARE CUT OFF HERE. A head that exists to shape the trunk (the CE refinement head) has
    # no contract slot, so it must not reach the bundle: the conversion is given a graph whose outputs are exactly
    # the deployed ones, and the dropped heads' weights simply do not exist in the artifact.
    keep = {"llr_flat", "noise_flat", "ch_est_flat", "dmrs_noise"}
    extra = [n for n in model.output_names if n not in keep]
    if extra:
        print(f"export drops training-only output(s): {', '.join(extra)}")
        def produced_by(tensor):
            """The layer that produced this output tensor (Keras 3 keeps it in `_keras_history`)."""
            try:
                return tensor._keras_history[0].name          # noqa: SLF001 - Keras exposes no public route
            except Exception:                                  # noqa: BLE001 - fall back to "keep it"
                return ""
        kept = {k: v for k, v in model.output.items() if produced_by(v) not in extra}
        model = tf.keras.Model(model.inputs, kept)
    # The input shape is taken from the model rather than from the folded contract: the spatialised
    # trunk has a different one, and a hardcoded shape produces a bundle that converts cleanly and
    # then fails at the binding point, which is the one place the check has to hold.
    shape = [int(d) for d in model.inputs[0].shape[1:]]
    converted = ct.convert(
        model,
        inputs=[ct.TensorType(name="x", shape=(1, *shape), dtype=np.float16)],
        compute_precision=ct.precision.FLOAT16,
        minimum_deployment_target=ct.target.iOS17,
        convert_to="mlprogram")
    # THE MAIN HEAD'S WIDTH IS THE CONDITIONING STRIDE WHEN THE MODEL IS CONDITIONED, NOT THE MODULATION's qm.
    # A conditioned trunk writes COND_STRIDE values per symbol (8), so its llr head is NOF_SYMBOLS * 8 channels;
    # the contract check used qm, which is right only when the caller happens to pass 256QAM, whose bits per
    # symbol equal the stride. Exporting a QPSK-nominal conditioned model with `--modulation QPSK` asked for
    # 14 * 2 = 28 channels against the graph's 112 and refused a valid checkpoint (2026-11-05).
    head_qm = D3.COND_STRIDE if cond else qm
    converted = rename_outputs(converted, head_qm, list(model.output_names))
    # EVERY metadata write goes through a SPEC and is REBUILT into a model, because `get_spec()` hands back a COPY:
    # mutating the returned spec and then saving the MODEL silently drops the write -- which is exactly what
    # happened on the first export of a conditioned bundle (the metadata came out holding only coremltools' own
    # keys, and the engine would have refused the bundle it declares). `rename_outputs` above already uses this
    # pattern for the head names.
    # `cond` is a PARAMETER and not the model's attribute: the export-only path loads the `.keras` from disk, and
    # an attribute set at build time does not survive that -- measured 2026-10-16, when an export-only smoke run
    # wrote a conditioned bundle with no declaration at all, which the engine would then have refused.
    # The SNR RANGE the reporting heads were trained on, declared by the bundle itself.
    #
    # WHY IT IS HARD-WIRED AND NOT MEASURED AT RUN TIME: a network does not extrapolate. Measured 2026-10-16 on a
    # model trained on a 20-32 dB corpus, replayed over prescribed-SNR grids: its published SINR read 26.4 dB at
    # 0 dB, 6 dB and 24 dB alike, because every one of those inputs is outside what it ever saw -- while the
    # classical estimator tracked the prescribed SNR to within 0.4 dB. The chain must therefore be able to ask the
    # bundle where its measurements MEAN something, and the only honest source for that answer is the training set.
    if snr_range is not None:
        spec = converted.get_spec()
        spec.description.metadata.userDefined["depth3_snr_range"] = f"{snr_range[0]:.2f},{snr_range[1]:.2f}"
        converted = ct.models.MLModel(spec, weights_dir=converted.weights_dir)
    if sinr_cal:
        # THE PUBLISHED SINR'S CALIBRATION, declared by the artifact that needs it (design section 19.172). The arm's
        # noise head estimates a post-equalisation noise whose scale does not coincide with the classical chain's, so
        # the scheduler was reading a SINR 1.2-3.4 dB low -- in the DEFAULT reporting mode as well, because the arm
        # publishes its own post-equalisation noise in either mode. The correction is affine IN DB
        # (`slope * published + offset`) and per modulation, which is what a slope error needs; it is measured
        # against the classical chain's publication on the corpus and validated on held-out captures, and it never
        # touches the LLR path (the main head is scaled by S_llr, not by this map).
        spec = converted.get_spec()
        spec.description.metadata.userDefined["depth3_sinr_cal"] = ";".join(
            f"{qm_}:{sinr_cal[qm_][0]:.4f},{sinr_cal[qm_][1]:.4f}" for qm_ in sorted(sinr_cal))
        converted = ct.models.MLModel(spec, weights_dir=converted.weights_dir)
    if cond or getattr(model, "_depth3_cond", False):
        spec = converted.get_spec()
        spec.description.metadata.userDefined["depth3_layout"] = "modcond"
        spec.description.metadata.userDefined["depth3_qm_set"] = ",".join(str(qm_) for qm_ in D3.COND_QM_ORDER)
        spec.description.metadata.userDefined["depth3_head_stride"] = str(D3.COND_STRIDE)
        # The ranges are written through a spec each time because `get_spec()` copies (see the note above): two
        # writes to two different copies would keep only the last one.
        if snr_range is not None:
            spec.description.metadata.userDefined["depth3_snr_range"] = f"{snr_range[0]:.2f},{snr_range[1]:.2f}"
        converted = ct.models.MLModel(spec, weights_dir=converted.weights_dir)
    # A conditioned bundle and a per-modulation 256QAM bundle have the same main-head width (14 * 8 = 112
    # channels), so a shape-based check cannot tell them apart -- and they are not interchangeable: one serves
    # every modulation, the other one. The bundle therefore SAYS which contract it follows (written above, through
    # the spec), and the engine reads the declaration rather than inferring a layout from a shared width.
    # THE GEOMETRY, declared by the bundle for the same reason the layout is: this arm assembles a FIXED-WIDTH plane
    # (612 subcarriers), so a bundle exported for another width cannot serve this build -- the runtime would reject
    # its input on every single reception, which reads as "the model is broken" rather than "the model is for another
    # cell". Declared FROM the exported shape, so the declaration cannot drift from the graph (design section 19.162).
    spec = converted.get_spec()
    spec.description.metadata.userDefined["depth3_nsc"] = str(shape[0])
    converted = ct.models.MLModel(spec, weights_dir=converted.weights_dir)
    converted.save(path)
    print(f"wrote the fp16 deployment graph to {path} (input {[1, *shape]}, depth3_nsc={shape[0]})")


def cli_sinr_cal(args):
    """{"bits_per_symbol": (slope, offset)} from `--sinr-cal`, or None."""
    if not args.sinr_cal:
        return None
    out = {}
    for entry in args.sinr_cal.split(";"):
        if not entry.strip():
            continue
        qm_text, _, cal_text = entry.partition(":")
        slope_text, _, offset_text = cal_text.partition(",")
        qm = int(qm_text)
        if qm not in D3.COND_QM_ORDER:
            raise SystemExit(f"--sinr-cal: {qm} is not one of the declared modulations {D3.COND_QM_ORDER}")
        slope, offset = float(slope_text), float(offset_text)
        # A SANITY BAND, because this string is applied to the PUBLISHED SINR (a positive number in dB) and a
        # coefficient pair fitted in the NOISE space (negative dB) has its offset negated on the way here. Measured
        # 2026-10-18: declaring the noise-space offset as-is turned a reception published at 17.07 dB into 20.83
        # where it belonged at 18.20; the scheduler believed it, granted 64QAM for the UE's signalling, and attach
        # failed on every leg that carried the declaration. The band cannot tell right from wrong by itself, so the
        # transform is also PRINTED example by example below.
        if not (0.0 < slope <= 3.0):
            raise SystemExit(f"--sinr-cal: slope {slope} for Qm={qm} is outside (0, 3]; a slope is a dB-for-dB "
                             f"correction and cannot be zero, negative or large")
        if abs(offset) > 20.0:
            raise SystemExit(f"--sinr-cal: offset {offset:+.3f} dB for Qm={qm} is larger than 20 dB; the published "
                             f"SINR would move into a range nothing validated")
        out[qm] = (slope, offset)
        print(f"sinr-cal: the published SINR is corrected as {slope:.4f}*x {offset:+.4f}, i.e. "
              f"10 dB -> {slope * 10.0 + offset:.2f} dB, 20 dB -> {slope * 20.0 + offset:.2f} dB, "
              f"25 dB -> {slope * 25.0 + offset:.2f} dB (Qm={qm}; it multiplies the SINR, not the noise)")
    return out


def cli_snr_range(args):
    """The `--snr-range` knob as a pair, or None. Shared by the two export paths so they cannot disagree."""
    if not args.snr_range:
        return None
    low, high = (float(value) for value in args.snr_range.split(","))
    if high <= low:
        raise SystemExit(f"--snr-range {args.snr_range}: the upper bound is not above the lower one")
    return (low, high)


# ── THE TRUNK'S STRUCTURE, READ BACK FROM THE MODEL ──────────────────────────────────────────────────────────
# Every pattern below is the inverse of a construction site in `build()`. The flags are NOT stored in the `.keras`
# archive, and `--export-only` routinely loads an archive produced by another machine's run, so a bucket rebuilt from
# the command line is correct only by coincidence. That coincidence held while the bucket feature existed and the trunk
# was plain dense/depthwise; it stopped holding when SE (B), the dense cross-block projection (C) and its entry plane
# (Ce) were added, because those levers were never taught to this function. Measured 2026-11-28: `--export-buckets 108`
# over the 36-block SE+entry model exited 0, wrote a bundle, and had silently dropped 36 `dproj*_1x1` and 72 `se*_fc*`
# weights -- a second, different network that loads, passes the contract and runs fast. Reading the structure from the
# source is the only form of this fix that cannot drift again, because the signature check below turns any unread lever
# into a hard error instead of a plausible number.
_BLOCK_LAYER_RE = re.compile(r"^(cv|dw)(\d+)_(\d+)x(\d+)_d(\d+)$")

# The ONLY layers a bucket may hold fewer of than its source: heads that shape the trunk during training, and the
# reporting heads a `--no-reporting-heads` run never built. Anything else missing means the bucket is not the source,
# and that must stop the export rather than be printed and forgotten.
_DROPPABLE_LAYER_RE = re.compile(r"^(ce_res_1x1|sym_aux_1x1|ch_est_1x1|dmrs_noise_1x1)$")


def _layer_producer(tensor):
    """The layer that produced `tensor` (Keras 3 keeps it in `_keras_history`)."""
    try:
        return tensor._keras_history[0].name          # noqa: SLF001 - Keras exposes no public route
    except Exception:                                  # noqa: BLE001 - "unknown" is a valid answer here
        return ""


def _concat_producers(layer):
    """The producers of a Concatenate's inputs, in the order `build()` handed them over."""
    inputs = layer.input
    if not isinstance(inputs, (list, tuple)):
        inputs = [inputs]
    return [_layer_producer(t) for t in inputs]


def layout_of_model(model):
    """The layout a checkpoint's input plane carries, read from the plane's shape.

    `finish_run.sh` exports every run with `--layout spatial`, which is right for the s2w2 family and wrong for
    anything trained folded. The shape says which it is: the folded plane keeps the file's `(width, 1, channels)`
    form, the spatial one has a symbol axis of `NOF_SYMBOLS`, and `probe8` is the only fourteen-symbol plane with
    eight channels.
    """
    shape = [int(d) for d in model.inputs[0].shape[1:]]
    if len(shape) != 3:
        raise ValueError(f"the checkpoint's input plane is {shape}; build() makes (width, symbols, channels)")
    _, symbols, channels = shape
    if symbols == 1:
        return "folded"
    if symbols != NOF_SYMBOLS:
        raise ValueError(f"the checkpoint's plane has {symbols} symbol(s) where the contract has {NOF_SYMBOLS}")
    return "probe8" if channels == 8 else "spatial"


def trunk_flags_from_source(source, layout):
    """`build()` flags recovered from the trained model itself.

    Returns `{"build": {...}, "qm": int, "summary": str}`; the caller adds `width` and `dtype`. Raises rather than
    guessing: a flag this function cannot read is a flag that would silently change the graph, and the point of the
    exercise is that such a change must be loud.
    """
    names = [layer.name for layer in source.layers]
    name_set = set(names)

    by_index = {}
    for name in names:
        match = _BLOCK_LAYER_RE.match(name)
        if match is not None:
            by_index[int(match.group(2))] = (match.group(1), int(match.group(3)), int(match.group(5)))
    if not by_index:
        raise ValueError("the source has no block layer (cv{i}_KxK_dD or dw{i}_KxK_dD): it is not a depth-3 trunk")
    indices = sorted(by_index)
    if indices != list(range(len(indices))):
        raise ValueError(f"block layers are numbered {indices}; build() makes 0..N-1, so this is not its graph")
    blocks = len(indices)
    kinds = {by_index[i][0] for i in indices}
    k_sizes = {by_index[i][1] for i in indices}
    if (len(kinds) != 1) or (len(k_sizes) != 1):
        raise ValueError(f"the blocks disagree on kind/kernel: {sorted(kinds)} {sorted(k_sizes)}")
    kind = kinds.pop()
    ksize = k_sizes.pop()
    rates = [by_index[i][2] for i in indices]
    period = next((p for p in range(1, blocks + 1) if all(rates[i] == rates[i % p] for i in range(blocks))), blocks)
    dilations = tuple(rates[:period])

    # ★ RECURRENCE IS VISIBLE IN THE LAYER LIST. A statically unrolled trunk creates ONE stage layer per block and one
    # StepBias per iteration, so the number of distinct block layers is `recurrent_blocks` and the number of step
    # biases is `recurrent_loops`. Counting biases is exact: every loop gets its own (zero-initialised) vector, and
    # nothing else in the graph is named `stepbias*`. A source with no step bias is the plain feed-forward trunk, and
    # then `recurrent_loops` is zero and `blocks` is the depth, exactly as before.
    step_biases = [name for name in names if name.startswith("stepbias")]
    recurrent_loops = len(step_biases)
    recurrent_blocks = blocks if recurrent_loops else 0

    entry = source.get_layer("entry_1x1")
    in_total = int(entry.kernel.shape[2])
    c_hid = int(entry.kernel.shape[3])
    smooth_k = 0
    if "smooth_ms" in name_set:
        smooth_k = int(source.get_layer("smooth_ms").taps)
        if (in_total % 2) != 0:
            raise ValueError(f"--smooth-k doubles the entry width, but entry_1x1 reads {in_total} channel(s)")
        in_total //= 2
    base_channels = {"folded": D3.NOF_CHANNELS, "probe8": 8}.get(layout, D3.NOF_CHANNELS_SPATIAL)
    # `build()` takes the WIDENED channel count: the four conditioning planes are appended by the dataset, and the
    # builder's `cond` flag only decides the head's stride and layout. Passing the pre-conditioning 12 built a graph
    # whose entry projection read 12 channels against the source's 16 -- caught by the weight-signature check, which is
    # the point of having one.
    cond = (in_total == base_channels + len(D3.COND_QM_ORDER))
    if (in_total != base_channels) and not cond:
        raise ValueError(f"layout {layout} expects {base_channels} input channel(s) (+{len(D3.COND_QM_ORDER)} when "
                         f"conditioned); the source carries {in_total}. The layout passed does not describe this graph")
    in_channels = in_total

    # BOTTLENECK is a divisor, not a flag: its 3x3 layers are `cv` like the plain dense block, so the only evidence is
    # the squeeze layer, whose output width is c_hid over the divisor.
    dense_bottleneck = 0
    if "sq0_1x1" in name_set:
        narrow = int(source.get_layer("sq0_1x1").kernel.shape[3])
        if narrow <= 0 or (c_hid % narrow) != 0:
            raise ValueError(f"sq0_1x1 carries {narrow} channel(s), which does not divide c_hid {c_hid}")
        dense_bottleneck = max(2, c_hid // narrow)

    # GROUPS is the dense block's dial: a grouped Conv2D stores C/g input channels, so g is recoverable. The bottleneck
    # path does not take it (its 3x3 runs at the reduced width, groups=1).
    groups = 1
    if (kind == "cv") and (dense_bottleneck == 0):
        block0 = f"cv0_{ksize}x{ksize}_d{dilations[0]}"
        stored = int(source.get_layer(block0).kernel.shape[2])
        groups = max(1, c_hid // stored) if stored else 1
        if groups * stored != c_hid:
            raise ValueError(f"{block0} stores {stored} input channel(s); {c_hid} is not a multiple of it")

    fuse_relu = not any(f"relu{i}" in name_set for i in indices)

    se = "se0_gap" in name_set
    se_ratio = 8
    se_squeeze = "global"
    if se:
        units = int(source.get_layer("se0_fc1").kernel.shape[1])
        se_ratio = max(1, c_hid // units) if units else 8
        if isinstance(source.get_layer("se0_gap"), MaskedGlobalAverageOnPlane):
            se_squeeze = "alloc2"
        elif isinstance(source.get_layer("se0_gap"), MaskedGlobalAverage):
            se_squeeze = "alloc"

    mlp_expand = 1.0
    if "pw0a_1x1" in name_set:
        wide = int(source.get_layer("pw0a_1x1").kernel.shape[3])
        mlp_expand = wide / float(c_hid)
        if abs(mlp_expand * c_hid - wide) > 1e-6:
            raise ValueError(f"pw0a_1x1 carries {wide} channel(s), not a multiple of c_hid {c_hid}")

    # LEVER C, INCLUDING ITS ENTRY PLANE. The projection's input width is c_hid per visible tensor, and the ORDER of the
    # concatenation is what tells the entry plane apart from a second recent block (`--dense-skip-depth 2` has the same
    # width, so the width alone is ambiguous). The producers of `dcat{i}` are read instead of guessed.
    dense_skip = "dproj0_1x1" in name_set
    dense_skip_entry = False
    dense_skip_depth = 1
    if dense_skip:
        if recurrent_loops:
            # Layer 2's contract REQUIRES the entry plane in every block's visible set (build() refuses the recurrent
            # trunk without it), and a shared Concatenate has one node per iteration, so `layer.input` is not a
            # reliable description of the visible set here. The flags are therefore read from the construction rule
            # rather than from one node of a reused layer.
            dense_skip_entry = True
            dense_skip_depth = 1
        else:
            dcats = [i for i in indices if f"dcat{i}" in name_set]
            if not dcats:
                raise ValueError("the source carries dproj* but no dcat*: the cross-block projection has no visible set")
            # The tensor a block hands to `dcat{i}` is the one after its pointwise projection and ReLU
            # (`relu{i}b`), or the channel gate's output when --se sits between them; the block's own spatial layer
            # never reaches the concatenation. Matching only `relu{i}` silently read every source as depth 1.
            block_output = {}
            for i in indices:
                for name in (f"relu{i}", f"relu{i}b", f"se{i}_scale"):
                    block_output[name] = i
                if fuse_relu:
                    block_output[f"{kind}{i}_{ksize}x{ksize}_d{rates[i]}"] = i
            recent = 0
            for i in dcats:
                producers = _concat_producers(source.get_layer(f"dcat{i}"))
                if (i >= 1) and ("entry_relu" in producers):
                    dense_skip_entry = True
                recent = max(recent, sum(1 for name in producers
                                         if (name in block_output) and (block_output[name] != i)))
            dense_skip_depth = 1 + recent

    aux = "noise_flat" in name_set
    reporting = ("ch_est" in name_set) or ("dmrs_noise" in name_set)
    noise_to_llr = "llr_with_noise" in name_set
    llr_post = "llrp_dw" in name_set
    cst_head = "cst_res" in name_set

    # THE HEAD STRIDE IS THE MODULATION THE GRAPH DECLARES, not the one on the command line: a conditioned bundle always
    # carries COND_STRIDE per symbol, and a per-modulation bundle carries its own Qm. Read from the MODEL'S OUTPUT, not
    # from the head convolution: the spatial layout's `llr_1x1` emits `head_qm` channels and a Reshape turns them into
    # `14 * head_qm`, so the convolution's width is the stride only in the folded layout (measured here: llr_1x1 carried
    # 8 channels where the output carried 112 -- the first version of this check read the convolution and refused a
    # perfectly good model).
    llr_tensor = source.output["llr"] if isinstance(source.output, dict) else source.output[0]
    head_channels = int(llr_tensor.shape[-1])
    if (head_channels % D3.NOF_SYMBOLS) != 0:
        raise ValueError(f"the llr head carries {head_channels} channel(s), not a multiple of {D3.NOF_SYMBOLS} symbols")
    qm = head_channels // D3.NOF_SYMBOLS

    build_flags = dict(
        blocks=blocks, c_hid=c_hid, qm=qm, aux_heads=aux, smooth_k=smooth_k, layout=layout, in_channels=in_channels,
        cond=cond, reporting_heads=reporting, dense=(kind == "cv"), dense_bottleneck=dense_bottleneck,
        fuse_relu=fuse_relu, dilations=dilations, ksize=ksize, groups=groups, noise_to_llr=noise_to_llr,
        ce_aux=False, llr_post=llr_post, cst_head=cst_head, sym_aux=False, mlp_expand=mlp_expand, se=se,
        se_ratio=se_ratio, se_squeeze=se_squeeze,
        dense_skip=dense_skip or dense_skip_entry or (dense_skip_depth > 1),
        dense_skip_entry=dense_skip_entry, dense_skip_depth=dense_skip_depth,
        recurrent_blocks=recurrent_blocks, recurrent_loops=recurrent_loops)
    summary = (f"{blocks} blocks, {kind} k={ksize}, c_hid {c_hid}, dilations {dilations}, groups {groups}, "
               f"mlp x{mlp_expand:g}, se {'x' + str(se_ratio) if se else 'no'}, "
               f"dense-skip {'entry/' if dense_skip_entry else ''}{dense_skip_depth if dense_skip else 'no'}, "
               f"recurrent {recurrent_blocks}x{recurrent_loops} ({recurrent_blocks * recurrent_loops} effective), "
               f"cond {cond}, in {in_channels}, qm {qm}, "
               f"heads aux={aux} reporting={reporting}")
    return {"build": build_flags, "qm": qm, "summary": summary}


def rebuild_recurrent(source, loops, layout):
    """The SAME trained recurrent trunk unrolled a different number of times (Layer 3's dual graph).

    WHY REBUILD INSTEAD OF PRUNING A GRAPH. The unroll count is a Python loop in `build()`, so a `.keras` archive is
    tied to the K it was trained with; there is no "remove the last four iterations" operation on the saved graph. The
    stage weights, the entry projection and the heads are named identically for every K, however, so a fresh graph with
    the new K can be built and the weights copied BY NAME. That is exactly the property the parameter sharing buys:
    the Fast path and the Deep path differ in the number of calls, not in the weights. The first `min(K_src, K_new)`
    StepBias vectors are copied; a larger K starts its extra iterations at zero by construction.
    """
    arch = trunk_flags_from_source(source, layout)
    build_flags = dict(arch["build"])
    if build_flags.get("recurrent_loops", 0) <= 0:
        raise ValueError("rebuild_recurrent: the source is not a recurrent trunk (no stepbias layer)")
    if loops <= 0:
        raise ValueError("rebuild_recurrent: loops must be positive")
    build_flags["recurrent_loops"] = int(loops)
    width = int(source.inputs[0].shape[1])
    rebuilt = build(width=width, dtype="float32", **build_flags)
    src_layers = {layer.name: layer for layer in source.layers}
    copied, reset = 0, []
    for layer in rebuilt.layers:
        dst = layer.get_weights()
        if not dst:
            continue
        origin = src_layers.get(layer.name)
        if origin is None:
            # The only legal "new" tensors of a shorter/longer unroll are the step biases. Everything else is the
            # shared stage and must be present; a missing one would mean the rebuild changed the architecture.
            if not layer.name.startswith("stepbias"):
                raise ValueError(f"rebuild_recurrent: the source has no {layer.name}; the rebuild is not the same trunk")
            reset.append(layer.name)
            continue
        src = origin.get_weights()
        if (len(src) != len(dst)) or any(a.shape != b.shape for a, b in zip(src, dst)):
            raise ValueError(f"rebuild_recurrent: {layer.name} changed shape; the rebuild is not the same trunk")
        layer.set_weights(src)
        copied += 1
    effective = build_flags["recurrent_blocks"] * int(loops)
    print(f"rebuilt recurrent trunk: {build_flags['recurrent_blocks']} blocks x {loops} loops = {effective} effective, "
          f"{copied} weight tensor(s) copied, {len(reset)} step bias(es) fresh", flush=True)
    return rebuilt


def export_buckets(args, parser, source=None):
    """Exports the same weights as several narrow-band artefacts (model_network_design section 49).

    WHY BUCKETS EXIST: the ANE needs a static input shape, so a reception whose allocation is narrow is served by a
    graph compiled at that width; the runtime picks the smallest bucket that covers `12 * prb + 96` subcarriers. The
    weights do not depend on the width, so one weight set builds every artefact -- but the GRAPH does, which is why the
    structure is now read back from the source (see `trunk_flags_from_source`) instead of from the command line.

    WHAT THE CROP IS WORTH: for a fully-local trunk (conv/depthwise, ReLU, Add) cropping the plane to the allocation
    plus four PRB of margin reproduces the full-band outputs (measured 2026-11-06, w2/w2v1 family). THAT NO LONGER
    HOLDS FOR A MODEL WITH SE: the squeeze is a global average over the whole input window, so a narrower window gives
    a different gate -- everywhere, not just at the boundary, and no margin can fix a global reduction. Such a bucket
    is an APPROXIMATION of the full-band graph, and the field difference must be measured (tools/bucket_equivalence.py)
    before it is flown. Nothing here retrains anything.
    """
    if not args.export_buckets:
        return
    if not args.export_probe:
        parser.error("--export-buckets derives its file names from --export-probe")
    weights = args.export_only or os.path.join(args.out, "depth3_best.keras")

    head_qm = D3.BITS_PER_SYMBOL[args.modulation]
    if source is not None:
        arch = trunk_flags_from_source(source, args.layout)
        build_flags, head_qm = arch["build"], arch["qm"]
        print(f"bucket arch from source: {arch['summary']}")
        if args.modcond != build_flags["cond"]:
            print(f"bucket arch: --modcond {args.modcond} disagrees with the source (cond={build_flags['cond']}); "
                  f"the source wins")
        declared = D3.BITS_PER_SYMBOL[args.modulation] if not build_flags["cond"] else D3.COND_STRIDE
        if head_qm != declared:
            print(f"bucket arch: --modulation {args.modulation} declares stride {declared}, the head carries {head_qm}; "
                  f"the source wins")
    else:
        # NO SOURCE: the caller asked for a graph rather than a copy. The flags are then whatever the command line says,
        # which is exactly the case this function must not pretend is a bucket of an existing model.
        build_flags = dict(blocks=args.blocks, c_hid=args.c_hid, qm=head_qm, aux_heads=not args.no_aux,
                           smooth_k=args.smooth_k, layout=args.layout, in_channels=args.in_channels or 8,
                           cond=args.modcond, reporting_heads=not args.no_reporting_heads,
                           dense=args.dense_blocks, dense_bottleneck=args.dense_bottleneck, dilations=args.dilations,
                           ksize=args.kernel_size, groups=args.groups, noise_to_llr=args.noise_to_llr, ce_aux=False,
                           llr_post=args.llr_post, cst_head=args.cst_head, sym_aux=False,
                           mlp_expand=args.mlp_expand, se=args.se, se_ratio=args.se_ratio,
                           se_squeeze=args.se_squeeze,
                           dense_skip=args.dense_skip or args.dense_skip_entry or (args.dense_skip_depth > 1),
                           dense_skip_entry=args.dense_skip_entry, dense_skip_depth=args.dense_skip_depth,
                           recurrent_blocks=args.recurrent_blocks, recurrent_loops=args.recurrent_loops)

    for width in [int(w) for w in args.export_buckets.split(",") if w.strip()]:
        narrow = build(width=width, dtype=args.dtype, **build_flags)
        # WEIGHTS ARE COPIED, NOT RELOADED. A `.keras` archive carries the width the graph was built with, and loading
        # it into a graph built for another width fails on every layer past the divergence (41 objects in the first
        # attempt). The tensor shapes do not depend on the width -- they are 1x1 and depthwise convolutions -- so
        # assigning them in order is both correct and explicit about why.
        if source is not None:
            dst_layers = {w.path.rsplit("/", 1)[0] for w in narrow.weights}
            kept = [w for w in source.weights if w.path.rsplit("/", 1)[0] in dst_layers]
            dropped = sorted({w.path.rsplit("/", 1)[0] for w in source.weights
                              if w.path.rsplit("/", 1)[0] not in dst_layers})
            # A MISSING LAYER IS A DIFFERENT NETWORK, NOT A TIDY-UP. The old filter dropped whatever the bucket graph
            # did not have and printed it; that is how 108 lever weights left the 2026-11-28 export with exit code 0.
            illegal = [name for name in dropped if not _DROPPABLE_LAYER_RE.match(name)]
            if illegal:
                raise ValueError(
                    f"the bucket graph is missing {len(illegal)} layer(s) the source carries: {illegal}. A bucket "
                    f"must be the SAME network at a narrower width; a missing lever means build() was called without "
                    f"it, and train_depth3.py must read that lever from the source instead (trunk_flags_from_source)")
            if dropped:
                print(f"export drops training-only layer(s): {', '.join(dropped)}")
            # COMPARED BY NAME, NOT BY POSITION. Keras lists a functional model's weights in the order the layers were
            # BUILT, and the bucket's builder visits the same layers in a different order (the SE branch is created
            # inside the block loop, the projection after it). Zipping the two lists would therefore align mismatched
            # tensors whenever their shapes happen to agree -- the exact silent failure this check exists to prevent
            # -- so the comparison is a name->shape map and the copy is by name.
            src_sig = {w.path: tuple(w.shape) for w in kept}
            dst_sig = {w.path: tuple(w.shape) for w in narrow.weights}
            if src_sig != dst_sig:
                only_bucket = sorted(set(dst_sig) - set(src_sig))
                only_source = sorted(set(src_sig) - set(dst_sig))
                shape_diff = sorted(path for path in set(src_sig) & set(dst_sig) if src_sig[path] != dst_sig[path])
                raise ValueError(f"the bucket graph and its source do not hold the same weights: "
                                 f"bucket-only {only_bucket[:6]}, source-only {only_source[:6]}, "
                                 f"shape-differs {shape_diff[:6]}")
            src_by_path = {w.path: w for w in kept}
            for path, weight in {w.path: w for w in narrow.weights}.items():
                weight.assign(src_by_path[path])
        else:
            narrow.load_weights(weights)
        path = f"{args.export_probe.rsplit('.', 1)[0]}_w{width}.mlpackage"
        export_deployment(narrow, head_qm, path, cond=build_flags["cond"],
                          snr_range=cli_snr_range(args), sinr_cal=cli_sinr_cal(args))
        print(f"bucket width {width}: {path}")


def load_snr_nominal(path):
    """`snr_nominal` from either form of dataset path.

    The trainer accepts a directory of `.npy` arrays (memory-mapped, which is how a dataset larger than RAM is
    used), a comma-separated union of such directories, or the original compressed archive. One place downstream
    of the batch loader reads this array directly, and it was the last to know about only the archive -- a
    directory reached it as `IsADirectoryError` after three epochs had already been trained.
    """
    paths = open_dataset_paths(path)
    if len(paths) > 1:
        return np.concatenate([np.asarray(load_snr_nominal(one)) for one in paths])
    path = paths[0]
    if os.path.isdir(path):
        return np.load(os.path.join(path, "snr_nominal.npy"), mmap_mode="r")
    return np.load(path, allow_pickle=True)["snr_nominal"]


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--train", default="",
                        help="training dataset; comma-separate several directories to train on their "
                             "union (e.g. base,added) without rebuilding one dataset")
    parser.add_argument("--val", default="",
                        help="validation dataset; comma-separated directories are unioned the same way")
    parser.add_argument("--out", default="", help="run directory; not needed with --export-only")
    parser.add_argument("--modulation", default="256QAM")
    parser.add_argument("--modcond", action="store_true",
                        help="train the MODULATION-CONDITIONED model (design section 19.102): one bundle for "
                             "every modulation, with the Qm as four one-hot input channels and a main head "
                             "whose stride is COND_STRIDE. The dataset must carry mixed modulations (its `qm` "
                             "column already does) and --modulation only picks the sample's DEFAULT where the "
                             "file has none.")
    parser.add_argument("--snr-range", default="",
                        help="the SNR range (dB, 'min,max') the reporting heads were trained on, DECLARED in the "
                             "bundle as depth3_snr_range so the chain can tell a measurement the model is "
                             "entitled to make from one it extrapolated. Empty means: derive it from the training "
                             "set's own snr_nominal percentiles (1st to 99th) when training, and declare nothing "
                             "with --export-only -- a bundle that declares no range cannot be gated, and the "
                             "receiver says so once per arm.")
    parser.add_argument("--sinr-cal", default="",
                        help="affine calibration of the PUBLISHED SINR, per modulation, in dB: "
                             "'2:slope,offset;4:...;6:...;8:...'. Measured against the classical chain's own "
                             "publication (design section 19.172); it corrects the reporting path only.")
    parser.add_argument("--blocks", type=int, default=18)
    # ★ LAYER 2: PERIODIC UNROLLED RECURRENT TRUNK. `--recurrent-loops 0` keeps every existing command line on the
    # graph it was trained with (the project rule: a default must not change a reproducible run). `--recurrent` is the
    # one-flag form of the recipe this layer was designed for: six shared dense blocks, unrolled six times.
    parser.add_argument("--recurrent", action="store_true",
                        help="enable the Layer-2 recurrent trunk with its defaults (6 shared blocks x 6 loops = 36 "
                             "effective blocks); equivalent to --recurrent-blocks 6 --recurrent-loops 6")
    parser.add_argument("--recurrent-blocks", type=int, default=6, metavar="B",
                        help="independent blocks inside the shared recurrent stage (default 6)")
    parser.add_argument("--recurrent-loops", type=int, default=0, metavar="K",
                        help="static unroll count of the shared stage; 0 disables the recurrent trunk (default), "
                             "the Layer-2 recipe uses 6 (36 effective blocks at B=6)")
    # THE FREE ARCHITECTURE KNOB. Dilation changes neither the parameters nor the multiply-adds, only
    # how far each block looks, and the default cycle reaches 127 subcarriers against a measured
    # coherence length of 150-300. Empty means the default cycle, so old command lines reproduce.
    parser.add_argument("--dilations", default="",
                        help="comma-separated dilation cycle along the subcarrier axis "
                             "(default: 1,2,4,8 from the module constant)")
    # THE KERNEL SIDE IS A LEVER (architecture_levers_beyond_width L2): k=5 gives each mixing layer a
    # 5-subcarrier reach instead of 3 at 25/9 the weights of a k=3 depthwise, and a k=5 ANE kernel was
    # measured at 219-229 us. Default 3 keeps every old command line and checkpoint unchanged.
    parser.add_argument("--kernel-size", type=int, choices=(3, 5, 7), default=3, metavar="K",
                        help="spatial kernel side of the trunk's mixing layers (default 3)")
    # g=1 IS THE DENSE 3x3 that bought +18.6% and g=c-hid is depthwise; the doc lists 2 and 4 as the useful
    # middle. Kept separate from --kernel-size so the two levers are measured one at a time.
    parser.add_argument("--cst-head", action="store_true",
                        help="constellation-aware head: analytic 4*s/sigma^2 linear term plus a learned residual "
                             "(lever A; the exact max-log posterior needs one graph per modulation)")
    parser.add_argument("--dense-skip-init", choices=("random", "sum"), default="random",
                        help="how the dense connection's 2C->C projection starts. `sum` sets its kernel to [I; I] and "
                             "its bias to zero, so at step zero the block reproduces the baseline's residual y + h -- a "
                             "curriculum start rather than a change of graph")
    parser.add_argument("--dense-skip-depth", type=int, default=1, metavar="K",
                        help="how many earlier block outputs the dense connection also exposes (1 = current C: state "
                             "plus the block's own output; 2 also shows the previous block's output). Each extra "
                             "level costs one more C->C slice in the projection")
    parser.add_argument("--dense-skip-entry", action="store_true",
                        help="with the dense skip, also feed each block the ENTRY-plane features: the output of "
                             "entry_1x1 + entry_relu, i.e. the received signal plus the Qm conditioning after the "
                             "first projection, NOT the raw input. Implies --dense-skip; costs one more C->C 1x1 "
                             "per block")
    parser.add_argument("--dense-skip", action="store_true",
                        help="replace each residual sum with a dense cross-block connection: concatenate the block "
                             "output with the running state and project the pair back to c_hid with a 1x1. Later "
                             "blocks then see earlier features directly (lever C)")
    parser.add_argument("--se", action="store_true",
                        help="add squeeze-excite channel attention to every block (lever B). It re-weights the "
                             "channels from a global average instead of mixing them more, so it stacks with "
                             "--mlp-expand; about two hundred parameters and no extra per-element MACs. What "
                             "the average covers is --se-squeeze's choice")
    parser.add_argument("--se-ratio", type=int, default=8, metavar="R",
                        help="bottleneck ratio of the squeeze-excite gate (channels // R); default 8")
    parser.add_argument("--se-squeeze", choices=["global", "alloc", "alloc2"], default="global",
                        help="where the SE squeeze averages: 'global' over the whole window; 'alloc' weights by "
                             "channel SP_ALLOCATION of the BLOCK'S FEATURE MAP, which is a learned channel and not "
                             "the allocation (historical behaviour, kept so old checkpoints compute what they were "
                             "trained on); 'alloc2' weights by the allocation mask of the model's INPUT PLANE, the "
                             "statistic that does not move when a bucket crops the band")
    parser.add_argument("--mlp-expand", type=float, default=1.0, metavar="R",
                        help="expansion ratio of the pointwise block (1 = the current single 1x1; 2 doubles the "
                             "channel width inside the residual, adding a second 1x1 and a ReLU per block)")
    parser.add_argument("--sym-aux", action="store_true",
                        help="add a TRAINING-ONLY symbol-regression head (lever D); the loss weight is --w-sym and "
                             "the head is dropped at export, so the bundle is unchanged")
    parser.add_argument("--w-sym", type=float, default=0.1,
                        help="loss weight of the symbol head (only used with --sym-aux)")
    parser.add_argument("--llr-post", action="store_true",
                        help="add a residual 3-tap filter on the LLR plane (lever B; ~13 k parameters, applied on the "
                             "logits so the contract's bound is unchanged)")
    parser.add_argument("--ce-head", action="store_true",
                        help="add a TRAINING-ONLY channel-estimation head (supervised by the true H, weight --w-ch); "
                             "it is dropped at export, so the bundle is unchanged")
    parser.add_argument("--noise-to-llr", action="store_true",
                        help="feed the post_eq_noise head back as an extra input channel of the LLR demapper "
                             "(lever L6; the head separates errors at fixed |LLR|, see architecture_levers section 11)")
    parser.add_argument("--groups", type=int, default=1, metavar="G",
                        help="groups of the trunk's mixing conv (1 = dense, c-hid = depthwise); "
                             "must divide the channel count")
    parser.add_argument("--layout", choices=("folded", "spatial", "probe8", "unfolded"),
                        default="spatial",
                        help="'folded' is the superseded 64-channel contract, kept so the recorded "
                             "comparisons stay reproducible. 'spatial' is the contract now: the "
                             "symbol axis is a spatial axis, 12 channels per symbol. 'probe8' is "
                             "the R4.4 diagnostic arm that isolated the locality (8 channels); "
                             "'unfolded' is its old name and still works")
    parser.add_argument("--dense-blocks", action="store_true",
                        help="dense 3x3 instead of depthwise. Section 25.3 measured the same "
                             "latency for 5.7x the FLOPs, and depthwise is what caps the "
                             "per-position capacity the diagnosis points at")
    parser.add_argument("--fuse-relu", action="store_true",
                        help="carry the trunk's first activation inside the 3x3 convolution instead of as a "
                             "separate ReLU. Every layer boundary on the ANE is a tensor the runtime has to "
                             "materialise, and the c32 bucket graph is 101 compute operations of which 37 are "
                             "exactly these ReLUs. No weights change, so an existing snapshot exports to the "
                             "fused graph without retraining")
    parser.add_argument("--dense-bottleneck", type=int, default=0, metavar="N",
                        help="dense 3x3 on c_hid/N channels, squeezed into and expanded out of that "
                             "width inside the block. Keeps the joint space-and-channel mixing that "
                             "depthwise cannot express while the weights grow as C*C/N instead of "
                             "9*C*C: about 2.5x the depthwise block at N=2, cheaper than it at N=4. "
                             "Implies --dense-blocks; 0 keeps the previous architectures")
    parser.add_argument("--in-channels", type=int, default=0,
                        help="input channels of the unfolded trunk. 0 takes it from the batches, "
                             "which is the only value that cannot disagree with the data; the "
                             "export-only path has no batches and passes it explicitly")
    parser.add_argument("--c-hid", type=int, default=64,
                        help="trunk width. The contract freezes the tensor shapes, not the width "
                             "inside the network, and a per-position decision over a 256QAM "
                             "constellation needs more capacity than 64 channels gave it")
    parser.add_argument("--epochs", type=int, default=150)
    parser.add_argument("--batch", type=int, default=8)
    parser.add_argument("--lr", type=float, default=1e-3)
    parser.add_argument("--lr-decay", choices=("none", "cosine"), default="none",
                        help="cosine: decay the learning rate from --lr to --lr-min across this run's epochs; the "
                             "schedule is computed from the epoch number, so a resumed run continues it correctly")
    parser.add_argument("--lr-min", type=float, default=None,
                        help="final learning rate for --lr-decay cosine (default: --lr / 10)")
    parser.add_argument("--lr-decay-from", type=int, default=1,
                        help="epoch at which the decay starts at --lr; use the first epoch of a continuation so the "
                             "whole continuation is decayed instead of inheriting the position of the original run")
    parser.add_argument("--max-train", type=int, default=0, help="cap the training samples")
    parser.add_argument("--max-val", type=int, default=64)
    # XLA IS ON BY DEFAULT, AND `--no-jit` TURNS IT OFF. It changes only how the step is compiled, never the
    # exported bundle, and it is worth 1.3x to 2x of the epoch time. Leaving it opt-in meant every hand-written
    # command that forgot the flag trained at half speed with no visible symptom -- one arm of a comparison was
    # measured that way (the cliff run), which is exactly the confound a default is supposed to prevent.
    #
    # THE DEFAULT IS RESOLVED PER PLATFORM, NOT CHANGED: on Linux it is exactly "on", as it always was; on macOS it
    # is off unless this flag is written out, because tensorflow-metal has no XLA device (`resolve_xla`). Writing
    # `--jit` there still compiles, after a self-test and with a one-shot fallback.
    parser.add_argument("--jit", action=argparse.BooleanOptionalAction, default=True,
                        help="compile the training step with XLA (default: on; use --no-jit to disable). "
                             "On macOS the resolved default is off, because tensorflow-metal exposes no XLA "
                             "device; an explicit --jit there is honoured and self-tested. "
                             "TRAINING ONLY -- the bundle is exported from the Keras layers and the weights, so "
                             "this cannot change what the ANE runs (design section 19.218)")
    # THE DEVICE IS A CHOICE BECAUSE THE FASTER ONE IS NOT ALWAYS THE GPU. Measured on an M4 Pro with
    # tensorflow-metal 1.2.0 / TensorFlow 2.18.1, c_hid 32 and batch 8: 4.93 s/epoch on the Metal GPU against
    # 2.63 s/epoch on the CPU. Nothing about the graph changes here -- only which device the runtime may use.
    parser.add_argument("--no-gpu", action="store_true",
                        help="hide every GPU device and run on the CPU. OFF by default on every platform, so an "
                             "existing Ubuntu/CUDA command line keeps selecting its GPU exactly as before; "
                             "when it IS given the devices are hidden on Linux too. On macOS it is the faster "
                             "path for this network at the deployment width -- the Metal plugin measured 1.87x "
                             "SLOWER than the CPU at c_hid 32, batch 8, and only wins at c_hid 128 with "
                             "batch 32 -- and the plugin still lists its GPU after being hidden, which is why "
                             "the startup banner prints the placement rather than the device list")
    parser.add_argument("--target", choices=("coded", "genie"), default="coded",
                        help="'coded' is the contract's task. 'genie' replaces the label with the "
                             "hard decisions a receiver with the true channel would make, which "
                             "isolates per-position capacity from the estimation step")
    parser.add_argument("--snr-min", type=float, default=None,
                        help="keep only samples at or above this nominal SNR. A low-SNR label is "
                             "decided by the noise, so training on it cannot converge to a low "
                             "error rate; the high-SNR slice is the one with a reachable answer")
    parser.add_argument("--snr-max", type=float, default=None)
    # ★ LAYER 1: THE WIDTH SLICE OF A DETERMINISTIC MACRO-EXPERT. Inclusive PRB bounds, applied to
    # `alloc_nof_prb` on both the training and the validation loader. The narrow/wide split of the architecture
    # is `--prb-max 8` for the narrow expert and `--prb-min 9` for the wide one; the boundaries are PRB counts
    # because that is what the scheduler routes on, not bucket indices (a bucket is a static input SHAPE).
    parser.add_argument("--prb-min", type=int, default=None, metavar="PRB",
                        help="keep only allocations with at least this many PRBs (inclusive)")
    parser.add_argument("--prb-max", type=int, default=None, metavar="PRB",
                        help="keep only allocations with at most this many PRBs (inclusive)")
    # ★ THE MODULATION SLICE OF AN EXPERT. Comma-separated bits per symbol (2=QPSK, 4=16QAM, 6=64QAM, 8=256QAM);
    # a 256QAM-only expert is `--qm 8`. The value is the dataset's own `qm` column, so it needs no data copy.
    parser.add_argument("--qm", default="", metavar="LIST",
                        help="comma-separated bits-per-symbol values to keep (e.g. '8' for a 256QAM-only expert); "
                             "empty keeps every modulation")
    # HOW THE LLR TERM IS AVERAGED. "bits" is the historical objective: a sample's pull on the gradient is
    # proportional to its coded-bit count, which leaves narrow allocations with 2.4% of the weight although they are
    # 20% of the samples (improvement plan section 100). "sample" gives every reception one vote; "sqrt" is between.
    # DENSE frequency smoothing over one coherence bandwidth, added as a parallel branch of the input (0 = off).
    parser.add_argument("--smooth-k", type=int, default=0, metavar="K",
                        help="depthwise frequency kernel of K taps added as an input branch (0 disables)")
    parser.add_argument("--loss-norm", choices=sorted(L.LOSS_NORMS), default="bits",
                        help="average the LLR term per bit (bits), per reception (sample), or in between (sqrt)")
    # ★ THE PER-TB OBJECTIVE. Delivered bits are per-TB all-or-nothing; a bit average can improve while one TB stays
    # undecodable. `weight` gives a TB whose mean BCE exceeds --tb-tau up to 1+lambda times the pull; `hinge` adds a
    # relu(BCE - tau) penalty instead. Default off, so every existing command line trains exactly what it did.
    parser.add_argument("--tb-focus", choices=("off", "weight", "hinge", "code"), default="off",
                        help="reduce the LLR term per transport block: 'weight' upweights TBs near/above --tb-tau, "
                             "'hinge' penalizes them, 'code' hinges on the per-codeword decoder BCE "
                             "(needs --code-loss-weight); off keeps the historical bit average")
    parser.add_argument("--tb-tau", type=float, default=0.30, metavar="BCE",
                        help="the per-TB mean-BCE decodability edge for --tb-focus (default 0.30)")
    parser.add_argument("--tb-sigma", type=float, default=0.10, metavar="BCE",
                        help="width of the smooth edge for --tb-focus weight (default 0.10)")
    parser.add_argument("--tb-lambda", type=float, default=1.0, metavar="L",
                        help="strength: weight -> up to 1+L times the pull, hinge -> L times the relu penalty")
    parser.add_argument("--tb-norm", choices=("bits", "tb"), default="bits",
                        help="base weight of a TB in --tb-focus: bits (default; matches delivered bits, a 51-PRB TB "
                             "counts 25x a 4-PRB one) or tb (equal per TB, the ablation)")
    parser.add_argument("--w-llr", type=float, default=L.DEFAULT_WEIGHTS["llr"])
    parser.add_argument("--w-ch", type=float, default=L.DEFAULT_WEIGHTS["ch_est"])
    parser.add_argument("--w-noise", type=float, default=L.DEFAULT_WEIGHTS["post_eq_noise"])
    # THE CODE CONSTRAINT (architecture_levers section 93, item 1). The BCE above only says how well the
    # network predicts the genie LLRs; this term runs the real LDPC code's min-sum decoder on the network's
    # LLRs and charges it for the bits the decoder still gets wrong, so the gradient sees "did it decode"
    # instead of "was the LLR close". It costs `iterations` passes over a dense (46, 68, 384) view per
    # sample, and the measured price is 1.65x the epoch time at two samples and k=2 -- NOT a few percent
    # (code_loss.py). One sample out of the batch roughly halves that. Off by default: an unmodified
    # command line trains exactly what it trained before.
    parser.add_argument("--code-loss-weight", type=float, default=0.0, metavar="W",
                        help="weight of the decoder-in-the-loop BCE (0 disables the term entirely)")
    parser.add_argument("--code-loss-iterations", type=int, default=2, metavar="K",
                        help="min-sum iterations inside the code loss (default 2)")
    parser.add_argument("--code-loss-samples", type=int, default=1, metavar="S",
                        help="how many samples per batch carry the code loss (default 1)")
    parser.add_argument("--code-loss-from", type=int, default=1, metavar="EP",
                        help="first epoch the code loss is applied (default 1; later lets the LLR fit settle)")
    # THE SECOND PASS (architecture_levers section 93, item 2). The decoder's EXTRINSIC information is fed back
    # into the network as extra input channels and the trunk runs a second time, so the demapper can see what the
    # code's own constraint said about each bit -- the one thing it cannot compute itself. Training-side only for
    # now: a deployed chain would have to run a decoder between the two passes, which the C++ arm does not do yet.
    parser.add_argument("--decode-feedback-planes", type=int, default=0, metavar="N",
                        help="extrinsic channels fed to the second pass (0 disables; 8 = one per modulation bit, "
                             "1 = the per-symbol mean, i.e. the memo's 17-channel shorthand)")
    parser.add_argument("--decode-feedback-scale", type=float, default=20.0, metavar="S",
                        help="the feedback enters as clip(extrinsic / S, -3, 3) (default 20 = the calibrated "
                             "S_llr; tanh saturated and killed the gradient through the decoder)")
    parser.add_argument("--decode-feedback-detach", action="store_true",
                        help="stop the gradient at the decoder, like an inference chain with a real decoder")
    parser.add_argument("--decode-feedback-first-weight", type=float, default=0.5, metavar="W",
                        help="weight of the first pass's own BCE (deep supervision; 0 trains the first pass "
                             "only through the decoder path)")
    parser.add_argument("--no-aux", action="store_true", help="LLR head only, for the R2.4 ablation")
    parser.add_argument("--no-val", action="store_true",
                        help="skip the per-epoch validation pass. Selection is then meaningless and the run relies on "
                             "the tail weight average at the end; `--monitor-every` still gives a periodic health check")
    parser.add_argument("--monitor-every", type=int, default=0, metavar="N",
                        help="with --no-val: run the validation/BLER pass every N epochs (0 = never). This is the "
                             "health check that replaces the per-epoch number")
    parser.add_argument("--select-on", choices=("val", "band", "none"), default="val",
                        help="which epoch is the best one: the validation loss, or the BER of the low-SNR band")
    parser.add_argument("--resume", action="store_true",
                        help="continue from the state <out>/resume.json records, instead of starting over; the "
                             "state names its epoch-stamped weights file, and depth3_last.keras is a link to the "
                             "current one")
    parser.add_argument("--patience", type=int, default=0,
                        help="SNAPSHOT when the validation loss has not improved for this many epochs, then reset the "
                             "counter and keep training (it no longer terminates -- see --stop-on-early); 0 disables "
                             "the trigger")
    parser.add_argument("--min-delta", type=float, default=0.0,
                        help="improvement smaller than this does not count. 0 keeps the historical behaviour; raising "
                             "it makes the trigger fire sooner, and it is one of the two variables --control can change "
                             "while a run is going")
    parser.add_argument("--stop-on-early", action="store_true",
                        help="the OLD behaviour: end the run when the trigger fires instead of snapshotting and going "
                             "on. Off by default because a trigger is a fact about the curve, and a run that stops on it "
                             "cannot report what the next epochs would have done")
    parser.add_argument("--control", default="",
                        help="JSON re-read every epoch: {\"patience\": n, \"min_delta\": x}. Lets the trigger be "
                             "tightened or loosened without restarting the run; values present override the command "
                             "line for that epoch and are recorded in history")
    parser.add_argument("--snapshot-every", type=int, default=0,
                        help="write a full snapshot every this many epochs regardless of the trigger. These are the "
                             "points a training recipe can be compared at: same weights, same history up to that "
                             "epoch, same optimizer state -- a snapshot's json is a superset of resume.json")
    parser.add_argument("--workers", type=int, default=0,
                        help="threads that build batches while the accelerator runs; 0 keeps the loop serial on "
                             "Linux and selects a quarter of the cores (capped at three) on macOS, where the "
                             "loader is what the GPU waits on and more threads measured slower; an explicit N is "
                             "used as given on both")
    parser.add_argument("--prefetch", type=int, default=0,
                        help="batches to build ahead when --workers is set (defaults to 2x the workers)")
    parser.add_argument("--low-rank", type=int, default=0,
                        help="factorise the pointwise 1x1 into (c x rank) then (rank x c); 0 keeps the plain 1x1, "
                             "8 removes 512 of the 1024 multiply-adds per block at c_hid 32")
    parser.add_argument("--no-reporting-heads", action="store_true",
                        help="DROP the two reporting heads (ch_est, dmrs_noise) and keep post_eq_noise, which is "
                             "what scales the logits into LLRs. The publication then comes from the shared "
                             "measurement layer (design sections 22.2 and 19.263).")
    parser.add_argument("--llr-linear", action="store_true",
                        help="make the LLR head linear and bound it by clamping in the loss, "
                             "instead of a tanh whose gradient vanishes where confident bits live")
    parser.add_argument("--scale-init", type=float, default=1.0,
                        help="initial gain of the residual LayerScale. The refiner uses 0.1 because "
                             "it learns a correction on top of its input; this network learns the "
                             "whole mapping from scratch, and at 0.1 the eighteen blocks each shrink "
                             "their branch tenfold, so training stalls")
    parser.add_argument("--no-fold-scale", action="store_true",
                        help="keep the LayerScale as a separate multiply. Costs about 200 us on "
                             "the ANE (section 45.8); the default folds it into the convolution")
    parser.add_argument("--init", default="",
                        help="start from these weights instead of a fresh initialisation. A run "
                             "whose curve has not flattened can then be EXTENDED rather than "
                             "guessed at, which is what makes the epoch count a measurement")
    parser.add_argument("--export-only", default="",
                        help="export this trained .keras to the fp16 deployment graph and exit")
    parser.add_argument("--export-probe", default="",
                        help="also write the graph as a CoreML mlpackage, so the ANE probe "
                             "measures the artifact this script trains rather than a copy of it")
    parser.add_argument("--export-buckets", default="",
                        help="comma-separated subcarrier widths to ALSO export, one artefact each, from the same "
                             "weights (model_network_design section 49). For a conv/depthwise trunk cropping the plane "
                             "to the allocation plus four PRB is bit-exact and needs no retraining; with --se the "
                             "gate reads beyond the allocation, so a bucket is an APPROXIMATION whose field difference "
                             "has to be measured -- except under --se-squeeze alloc2, whose squeeze reads the "
                             "allocation only, so the bucket keeps the full band's gate. The buckets exist because "
                             "the ANE wants a static shape. Ignored without --export-probe, which names the base "
                             "artefact the names derive from.")
    parser.add_argument("--export-fast-loops", type=int, default=0, metavar="K",
                        help="with --export-only, ALSO export the same trained recurrent trunk unrolled K times "
                             "(Layer 3's Fast path; e.g. 2). The stage weights are copied by name, so the two "
                             "artefacts share one weight set and differ only in unroll depth. 0 disables.")
    parser.add_argument("--probe-graph", default="",
                        help="build the graph from the architecture flags, export it and EXIT "
                             "without training, so ANE placement and latency can be measured "
                             "before a training run is paid for. The weights are random: the "
                             "artifact is for measurement and must never receive")
    parser.add_argument("--no-residual", action="store_true",
                        help="plain block stack. It collapses (section 12.9); kept so the "
                             "failure can be reproduced rather than remembered")
    parser.add_argument("--dtype", choices=("float32", "float16"), default="float32",
                        help="training dtype. The exported artifact is fp16 regardless")
    parser.add_argument("--bler-every", type=int, default=5,
                        help="evaluate coded BLER every N epochs. Decoding dominates the "
                             "validation cost, so it is sampled rather than run every epoch")
    parser.add_argument("--bler-check", action="store_true",
                        help="decode PERFECT LLRs on a few validation samples and exit. The rate "
                             "must be zero, which is what proves the metric can reach zero rather "
                             "than merely being small")
    parser.add_argument("--snr-weight", type=float, default=0.0, metavar="LAMBDA",
                        help="weight each TRAINING sample by 1 + LAMBDA * exp(-((snr - THR_QM[modulation]) / sigma)^2), "
                             "with sigma from --snr-sigma and the thresholds measured on the corpus. The delivered-bits "
                             "metric is decided by the receptions near the decoder threshold -- measured 2026-11-07, fifteen "
                             "256QAM receptions at 25 dB carried the whole six percent gap between two epochs -- while the "
                             "global loss averages them away. Validation always reports the unweighted loss so runs stay "
                             "comparable. 0 disables the weighting")
    # THE WINDOW CAN BE MOVED OFF THE MEASURED THRESHOLD. --snr-weight centres on each modulation's own 50% crossing,
    # which for 256QAM is 20.91 dB; the whole-leg attribution puts 96% of the delivered-bit deficit at 20-26 dB, i.e.
    # ABOVE that centre, where the Gaussian has already decayed to about 1.1x. This knob moves the 256QAM centre only;
    # every other modulation keeps its measured threshold.
    parser.add_argument("--snr-center", type=float, default=None, metavar="DB",
                        help="override the SNR-weight centre for 256QAM only (default: that modulation's measured "
                             "threshold, 20.91 dB)")
    parser.add_argument("--width-weight", type=float, default=0.0, metavar="LAMBDA_W",
                        help="the SECOND axis of the loss weight: multiply each TRAINING sample's weight by "
                             "1 + LAMBDA_W for allocations of at most --width-max PRBs. The census puts every unit "
                             "the model loses on the narrowest allocations (256QAM at 3 or 8 PRBs), where the channel "
                             "estimate has the fewest subcarriers to average. Multiplies --snr-weight when both are "
                             "on. Validation stays unweighted. 0 disables it")
    parser.add_argument("--width-max", type=int, default=8, metavar="PRB",
                        help="the allocation width, in PRBs, at or below which --width-weight applies (default 8, "
                             "which is the census bin edge that carries the losses)")
    parser.add_argument("--snr-sigma", type=float, default=3.0, metavar="DB",
                        help="width of the threshold window for --snr-weight, in dB (default 3.0)")
    parser.add_argument("--group-report", type=int, default=5, metavar="N",
                        help="print the N worst (modulation x SNR band x transport-block size) GROUPS by validation "
                             "bit-cross-entropy, with how many samples and what share of the bits each carries. The "
                             "global validation loss cannot rank models whose difference lives in one group: measured "
                             "2026-11-07, two epochs eight tenths of a percent apart on the global loss were six percent "
                             "apart on delivered bits, and the whole difference was fifteen 256QAM receptions at 25 dB "
                             "carrying 4992-bit blocks. 0 disables the report")
    parser.add_argument("--bler-samples", type=int, default=24,
                        help="validation samples to decode for the coded BLER. Decoding is far "
                             "more expensive than a forward pass, so this is a subset; 0 skips it")
    parser.add_argument("--seed", type=int, default=20261013)
    args = parser.parse_args()
    args.dilations = parse_dilations(args.dilations)
    # `--recurrent` is the named recipe; `--recurrent-loops` stays the single knob so an experiment can unroll a
    # different number without a second switch (the early-exit export needs exactly that).
    if args.recurrent and args.recurrent_loops == 0:
        args.recurrent_loops = 6
    qm_filter = []
    if args.qm:
        for token in args.qm.split(","):
            token = token.strip()
            if not token:
                continue
            value = int(token)
            if value not in (2, 4, 6, 8):
                parser.error(f"--qm {value}: expected bits per symbol 2/4/6/8")
            qm_filter.append(value)
    if (args.tb_focus == "code") and (args.code_loss_weight <= 0.0):
        parser.error("--tb-focus code needs --code-loss-weight > 0 (it hinges on the decoder's per-codeword BCE)")
    # WHAT THE PROCESS WAS LAUNCHED WITH. The log is the only lasting record of a multi-hour run, and a
    # restart is where flags drift: on 2026-11-03 a restart dropped `--bler-samples 0`, the default 24
    # took over, and the first decode killed a run that had been healthy for fourteen epochs. The old
    # per-modulation logs cannot say what their batch was for exactly this reason.
    print("argv: " + " ".join(sys.argv[1:]), flush=True)
    # THE LOGGER IS QUIET BEFORE THE FIRST TENSOR IS BUILT. It used to be set below, after the two banner lines;
    # it moves up by two statements so the macOS self-test below cannot print framework chatter into a log that
    # is the record of a multi-hour run. Nothing between the old and the new position produces output.
    tf.get_logger().setLevel("ERROR")
    # ★ THE DEVICE CHOICE COMES FIRST, BEFORE ANY OP. `set_visible_devices` is only honoured before the
    # runtime is initialised, so `--no-gpu` cannot wait until the model is built (see `hide_gpus`).
    if args.no_gpu and hide_gpus():
        print("gpus: all GPU devices hidden (--no-gpu); the step will run on the CPU", flush=True)
    # ★ THE MACOS BACKEND IS ASKED FOR BEFORE ANY OP RUNS, AND ITS BANNER IS PRINTED LATER. Growth-based allocation
    # has to be requested before the runtime is initialised, and the XLA self-test a few lines down builds tensors
    # -- taking the setting here is what keeps a `--jit` run from having its memory-growth request silently
    # refused. What was found is reported below, once the XLA and pipeline decisions it describes are known.
    runtime = configure_macos_runtime() if IS_DARWIN else None
    # ★ THE XLA DECISION, BEFORE ANYTHING IS BUILT. On Linux this resolves to the flag's value, unchanged. macOS
    # takes it here because the graph it affects is the training step and the reason for a change has to be in
    # the log before the first epoch, not in a traceback at the first batch (see `resolve_xla`).
    args.jit, xla_note = resolve_xla(args.jit, sys.argv[1:])
    if IS_DARWIN and args.jit:
        xla_ok, xla_why = xla_self_test()
        if not xla_ok:
            args.jit = False
            xla_note = f"off -- the requested XLA step could not be compiled on this backend ({xla_why})"
    print(f"xla: {'on' if args.jit else 'off'}", flush=True)
    if xla_note:
        print(f"xla: {xla_note}", flush=True)
    # ★ THE BATCH-PIPELINE CONCURRENCY, RESOLVED ONCE. On Linux this is exactly the `args.workers` /
    # `args.prefetch or 2 * args.workers` pair the epoch loop used to spell out; on macOS it supplies the
    # default thread count that stops the Apple GPU waiting for batches (see `pipeline_defaults`).
    workers, prefetch = pipeline_defaults(args)
    # ★ THE SEED THE WHOLE RUN USES. `tf.random.set_seed` alone does not reach Keras 3's initialisers, which draw
    # from a global Keras `SeedGenerator`; two runs that differed only in --out were therefore initialised
    # differently whatever --seed said (verified on the monitor set: same seed, two processes, different loss at
    # epoch 1). `set_random_seed` seeds Python, NumPy, TensorFlow and that generator together, so the shuffle
    # (seeded separately in `Batches`) and the initial weights are both a function of --seed.
    tf.keras.utils.set_random_seed(args.seed)
    if IS_DARWIN:
        report_macos_runtime(runtime, workers, prefetch, args.jit)
        if args.dtype != "float32":
            # NOT A WARNING ABOUT A CHANGE: the arithmetic is the Ubuntu arithmetic. It says so, because a reader of a
            # macOS log has to be able to tell that `--dtype float16` here means the same graph and the same loss
            # precision as it does there, and that build()'s warning about fp16 stalling still applies.
            print(f"platform: --dtype {args.dtype}: the loss and the LLR scaling are still computed in float32 and "
                  f"ChannelGate still multiplies in float32 before casting back, so this run's numbers are the "
                  f"Ubuntu run's; build() still documents that fp16 training stalls", flush=True)
    if args.layout == "unfolded":
        # The name the R4.4 runs were recorded under. Kept so their command lines still run.
        print("--layout unfolded is the old name of probe8")
        args.layout = "probe8"

    if args.export_only:
        exported = tf.keras.models.load_model(
            args.export_only, compile=False, custom_objects=CUSTOM_OBJECTS)
        if not args.export_probe:
            parser.error("--export-only needs --export-probe")
        # ★ THE CHECKPOINT SAYS WHICH LAYOUT IT IS. The flag defaults to the deployed layout, and a run trained
        # folded would otherwise be exported as a spatial graph: the bucket path reads the layout back, so the
        # mismatch is loud there, but the plain deployment export would build the wrong input. Reading it off the
        # plane's shape keeps `finish_run.sh` (which passes `--layout spatial` unconditionally) correct for both.
        layout = layout_of_model(exported)
        if args.layout != layout:
            print(f"export: the checkpoint's plane is {layout}, not --layout {args.layout}; exporting it as {layout}",
                  flush=True)
            args.layout = layout
        # The range has to come from the knob on this path: --export-only loads a `.keras` and no dataset, so
        # there are no `snr_nominal` percentiles to derive it from (see the note where training derives it).
        export_deployment(exported, D3.BITS_PER_SYMBOL[args.modulation], args.export_probe,
                          cond=args.modcond, snr_range=cli_snr_range(args), sinr_cal=cli_sinr_cal(args))
        if args.export_fast_loops:
            # ★ LAYER 3: THE FAST GRAPH IS THE SAME TRUNK, FEWER UNROLLS. `rebuild_recurrent` copies every stage
            # tensor by name, so the two bundles are one trained model deployed at two depths -- the whole premise of
            # the early-exit cascade. The naming is derived from --export-probe so a downstream script can find it.
            fast = rebuild_recurrent(exported, args.export_fast_loops, args.layout)
            fast_path = f"{args.export_probe.rsplit('.', 1)[0]}_k{args.export_fast_loops}.mlpackage"
            export_deployment(fast, D3.BITS_PER_SYMBOL[args.modulation], fast_path,
                              cond=args.modcond, snr_range=cli_snr_range(args), sinr_cal=cli_sinr_cal(args))
        export_buckets(args, parser, source=exported)
        return 0

    qm = D3.BITS_PER_SYMBOL[args.modulation]
    # The channel count follows the packing the layout names, so the trunk cannot be built for a
    # layout the batches do not produce. The batches are then checked against it rather than
    # believed: a `--layout` that disagrees with the data is the kind of error that trains happily
    # and deploys into a shape the seam cannot fill.
    in_channels = args.in_channels or {"folded": D3.NOF_CHANNELS, "probe8": 8}.get(
        args.layout, D3.NOF_CHANNELS_SPATIAL)
    if args.modcond:
        # The conditioning is FOUR EXTRA INPUT CHANNELS, appended by the dataset at sample time (it is the sample
        # that knows its Qm). The model therefore takes the data's channel count, and this is the one place that
        # adds them -- build() must not widen again, and the check below compares the two numbers.
        in_channels += len(D3.COND_QM_ORDER)

    if args.probe_graph:
        # Architecture -> ANE latency, before paying for a training run. The weights are random and
        # the artifact must never reach a receiver: it exists to be measured. `--in-channels` and
        # the architecture flags are the whole input, so no dataset is needed.
        print(f"probe graph: layout {args.layout}, {in_channels} input channels, "
              f"c_hid {args.c_hid}, {args.blocks} blocks -- RANDOM WEIGHTS, measure only")
        probe_model = build(blocks=args.blocks, c_hid=args.c_hid, qm=qm, aux_heads=not args.no_aux, low_rank=args.low_rank,
                            reporting_heads=not args.no_reporting_heads,
                            residual=not args.no_residual, dtype=args.dtype,
                            fold_scale=not args.no_fold_scale, scale_init=args.scale_init,
                            llr_linear=args.llr_linear, dense=args.dense_blocks,
                            dense_bottleneck=args.dense_bottleneck, fuse_relu=args.fuse_relu,
                            layout=args.layout, in_channels=in_channels, cond=args.modcond,
                            dilations=args.dilations, ksize=args.kernel_size, groups=args.groups,
                            noise_to_llr=args.noise_to_llr, ce_aux=args.ce_head, llr_post=args.llr_post, cst_head=args.cst_head, sym_aux=args.sym_aux, mlp_expand=args.mlp_expand, se=args.se, se_ratio=args.se_ratio, se_squeeze=args.se_squeeze, dense_skip=args.dense_skip or args.dense_skip_entry or args.dense_skip_depth > 1,
                            dense_skip_entry=args.dense_skip_entry,
                            dense_skip_depth=args.dense_skip_depth,
                            recurrent_blocks=args.recurrent_blocks,
                            recurrent_loops=args.recurrent_loops,
                            smooth_k=args.smooth_k)
        export_deployment(probe_model, qm, args.probe_graph, cond=args.modcond)
        return 0

    # ★ THE ONE MACOS CONFIGURATION THAT CANNOT RUN. `--dtype float16` takes the Metal plugin into its
    # half-precision MPSGraph path, which SEGFAULTS on the first training step (EXC_BAD_ACCESS inside
    # `metal_plugin::MPSBinaryOpBase<Eigen::half>::Compute`, i.e. an fp16 multiply) -- reproduced with the
    # UNMODIFIED script, so it is an upstream plugin bug and not something this trainer can work around.
    # A segfault leaves no traceback, only a macOS crash dialog, which is how five of them were produced while
    # measuring this; refusing here turns that into one line with the reason. Training in float32 costs
    # nothing at deployment: `export_deployment` converts the bundle to fp16 regardless.
    if IS_DARWIN and args.dtype != "float32" and not allow_metal_fp16():
        parser.error(
            f"--dtype {args.dtype} on macOS: tensorflow-metal segfaults on the first training step "
            f"(EXC_BAD_ACCESS in libmetal_plugin's half-precision binary op; the unmodified script crashes "
            f"the same way, so it is an upstream bug). Train in float32 -- the exported bundle is fp16 "
            f"either way -- or set DEPTH3_ALLOW_METAL_FP16=1 to try it anyway and expect a crash report "
            f"rather than a traceback")

    if not args.train or not args.val or not args.out:
        parser.error("--train, --val and --out are required unless --export-only or --probe-graph "
                     "is given")
    train = Batches(args.train, args.modulation, args.max_train, seed=args.seed,
                    snr_min=args.snr_min, snr_max=args.snr_max, target=args.target,
                    layout=args.layout, cond=args.modcond,
                    prb_min=args.prb_min, prb_max=args.prb_max, qm_filter=qm_filter)
    val = Batches(args.val, args.modulation, args.max_val, seed=args.seed + 1,
                  snr_min=args.snr_min, snr_max=args.snr_max, target=args.target,
                  layout=args.layout, cond=args.modcond,
                  prb_min=args.prb_min, prb_max=args.prb_max, qm_filter=qm_filter)
    qm = train.qm
    if args.modcond:
        # The head serves every modulation, so its stride is the widest one; the per-sample Qm travels as the
        # conditioning channels and as the label mask. This is the whole difference from a per-modulation run.
        print(f"train {train.n} samples, val {val.n} samples, MODULATION-CONDITIONED "
              f"(head stride {D3.COND_STRIDE}, {len(D3.COND_QM_ORDER)} conditioning channels, "
              f"modulations from the dataset)")
    else:
        print(f"train {train.n} samples, val {val.n} samples, {args.modulation} (Qm={qm})")
    if qm_filter:
        retained_qm = np.asarray(train.data["qm"])[train.order]
        retained_bits = int(np.asarray(train.data["nof_tb_bits"])[train.order].sum())
        print(f"modulation slice Qm {qm_filter}: {train.n} samples, {retained_bits} TB bits "
              f"({np.unique(retained_qm).tolist()})", flush=True)
    if args.prb_min is not None or args.prb_max is not None:
        # THE SLICE HAS TO BE IN THE LOG, not just in the argv: an expert's identity is its width range, and a
        # mistyped bound would otherwise be visible only by a sample count nobody has a reference for.
        retained = np.asarray(train.data["alloc_nof_prb"])[train.order]
        retained_bits = int(np.asarray(train.data["nof_tb_bits"])[train.order].sum())
        retained_qm = np.asarray(train.data["qm"])[train.order]
        census = " ".join(f"Qm{int(q)}:{(retained_qm == q).sum()}" for q in np.unique(retained_qm))
        print(f"width slice PRB [{args.prb_min if args.prb_min is not None else 0}, "
              f"{args.prb_max if args.prb_max is not None else 'max'}]: {retained.size} samples, "
              f"{retained_bits} TB bits, {census}", flush=True)

    # ★ THE DATA'S CHANNEL COUNT, WITHOUT BUILDING A SAMPLE. The old form called `train.sample(0)` for this one
    # integer and threw the rest away -- the bit unpack, the label plane, the masks and the noise target, which is
    # most of a sample's cost -- and the first epoch then rebuilt the same sample. `plane_channels()` reads the
    # layout and the file's own width, and returns the same number for every layout.
    from_data = int(train.plane_channels())
    if args.modcond:
        # The sample appends the four conditioning channels itself, so the model's input width is the data's plus
        # those four. Kept here rather than inside `plane_channels` so the two widths stay visibly different.
        from_data += len(D3.COND_QM_ORDER)
    # THE FEEDBACK CHANNELS ARE FILLED BY THE STEP, NOT BY THE DATA: the dataset still carries `from_data`,
    # and the graph is wider by exactly the planes the second pass appends.
    in_channels += args.decode_feedback_planes
    if from_data + args.decode_feedback_planes != in_channels:
        parser.error(f"--layout {args.layout} builds {in_channels} input channels but the data "
                     f"carries {from_data} (+{args.decode_feedback_planes} feedback)")
    print(f"layout {args.layout}, {in_channels} input channels")
    model = build(blocks=args.blocks, c_hid=args.c_hid, qm=qm, aux_heads=not args.no_aux, low_rank=args.low_rank,
                  reporting_heads=not args.no_reporting_heads,
                  residual=not args.no_residual, dtype=args.dtype,
                  fold_scale=not args.no_fold_scale, scale_init=args.scale_init,
                  llr_linear=args.llr_linear, dense=args.dense_blocks,
                  dense_bottleneck=args.dense_bottleneck, layout=args.layout, fuse_relu=args.fuse_relu,
                  in_channels=in_channels, cond=args.modcond, dilations=args.dilations, ksize=args.kernel_size, groups=args.groups,
                  noise_to_llr=args.noise_to_llr, ce_aux=args.ce_head, llr_post=args.llr_post, cst_head=args.cst_head, sym_aux=args.sym_aux, mlp_expand=args.mlp_expand, se=args.se, se_ratio=args.se_ratio,
                  # ★ THE SQUEEZE MODE MUST BE PASSED HERE TOO. The export path below passes it, but this
                  # fresh-training call did not, so `--se-squeeze alloc` built a GlobalAveragePooling2D gate
                  # and the flag was a no-op for every from-scratch run: the model trained with the
                  # width-DEPENDENT squeeze while the command line said otherwise (caught by loading a
                  # one-epoch smoke model and reading the layer type of se0_gap).
                  se_squeeze=args.se_squeeze,
                  dense_skip=args.dense_skip or args.dense_skip_entry or args.dense_skip_depth > 1,
                    dense_skip_entry=args.dense_skip_entry,
                    dense_skip_depth=args.dense_skip_depth,
                  recurrent_blocks=args.recurrent_blocks, recurrent_loops=args.recurrent_loops,
                  smooth_k=args.smooth_k)
    if args.dense_skip_init == "sum":
        model = init_dense_skip_as_sum(model)
    parameters = int(sum(np.prod(w.shape) for w in model.weights))
    print(f"parameters {parameters}  heads {sorted(model.output.keys())}")
    # THE RECEPTIVE FIELD IS A DESIGN PARAMETER, SO IT IS PRINTED WITH THE PARAMETER COUNT. It is the
    # one architecture number that costs nothing (dilation adds no weights and no multiply-adds), and
    # it was the only one that had no record in the run logs: the cycle lived in a module constant, so
    # two runs could differ in it and look identical in the log.
    effective_blocks = (args.recurrent_blocks * args.recurrent_loops if args.recurrent_loops > 0
                        else args.blocks)
    effective_dilations = (recurrent_dilations(args.recurrent_blocks, args.recurrent_loops, args.dilations)
                           if args.recurrent_loops > 0 else None)
    if effective_dilations is not None:
        print(f"recurrent trunk {args.recurrent_blocks} shared blocks x {args.recurrent_loops} loops "
              f"= {effective_blocks} effective blocks", flush=True)
        print(f"receptive field {receptive_field(effective_blocks, effective_dilations, args.kernel_size)} "
              f"subcarriers (cycle {','.join(str(d) for d in args.dilations)} x {args.recurrent_blocks} "
              f"blocks x {args.recurrent_loops} loops, kernel {args.kernel_size}x{args.kernel_size})")
    else:
        print(f"receptive field {receptive_field(args.blocks, args.dilations, args.kernel_size)} subcarriers "
              f"(cycle {','.join(str(d) for d in args.dilations)} x {args.blocks} blocks, kernel "
              f"{args.kernel_size}x{args.kernel_size})")
    if args.tb_focus != "off":
        target = ("the decoder's per-codeword BCE" if args.tb_focus == "code"
                  else "the LLR term")
        print(f"per-TB focus {args.tb_focus}: tau {args.tb_tau:g}, sigma {args.tb_sigma:g}, "
              f"lambda {args.tb_lambda:g}, norm {args.tb_norm} ({target} is reduced per transport block)",
              flush=True)
    if args.init:
        model.load_weights(args.init)
        print(f"started from {args.init}")

    # The scale is model-external per the contract, so the loss sees the LLR the quantizer sees. It is carried
    # PER SAMPLE (see Batches.sample): a conditioned batch mixes modulations whose limits differ.
    scale = D3.RANGE_LIMIT_FLOAT[args.modulation]
    # The width of the main head follows the CONTRACT in use, not the default modulation: a conditioned model
    # always carries COND_STRIDE per symbol (design section 19.102).
    head_channels = NOF_SYMBOLS * (D3.COND_STRIDE if args.modcond else qm)
    optimizer = tf.keras.optimizers.Adam(args.lr)
    weights = {"llr": args.w_llr, "ch_est": args.w_ch, "post_eq_noise": args.w_noise,
               "dmrs_noise": args.w_noise, "sym_est": args.w_sym,
               "code": args.code_loss_weight, "llr_first": args.decode_feedback_first_weight}

    # XLA is a TRAINING choice and cannot reach the deployed graph: the bundle is exported from the Keras
    # layer structure and the trained weights, so compiling the step changes nothing about what the ANE
    # runs (design section 19.218). It is here because the step is latency-bound on small ops, which is
    # exactly what a fused compilation can cut.
    #
    # IT IS A FACTORY AND NOT A DECORATOR BECAUSE MACOS MAY HAVE TO BUILD IT TWICE. `--jit` there is honoured
    # only after `xla_self_test` has compiled something, and if the real graph is still rejected the first call
    # rebuilds the body without XLA instead of ending a run whose dataset and weights are already in memory.
    # Both forms come from the same body, so they cannot disagree about what the loss is -- which is why there
    # is no second, eager implementation to keep in step. On Linux `compile_step` is called once, with the
    # resolved flag, and the function below is that compiled step.
    def compile_step(jit):
        @tf.function(jit_compile=bool(jit))
        def compiled(x, targets, training):
            with tf.GradientTape() as tape:
                # Every head leaves the model with the contract's `[width, channels]` tail, so one
                # reshape reads each of them and the loss cannot drift with the trunk's layout: the
                # spatial axes are an implementation detail that stops at the head.
                # THE LOSS IS FLOAT32 WHATEVER THE MODEL'S DTYPE. The heads are cast before anything is
                # computed, so `--dtype float16` narrows the graph and not the objective; on macOS, where the
                # Metal plugin's fp16 path is the one with the most caveats, this keeps the number in the log
                # comparable with the Ubuntu run of the same command line.
                def head_llr(heads):
                    """The LLR head with this run's own scaling and bound, shared by both passes."""
                    value = tf.reshape(tf.cast(heads["llr"], tf.float32),
                                       (-1, D3.NOF_SUBCARRIERS, head_channels)) * targets["scale"][:, None, None]
                    if args.llr_linear:
                        # The bound the contract asks for, applied where it is differentiable, per sample.
                        value = tf.clip_by_value(value, -targets["scale"][:, None, None],
                                                 targets["scale"][:, None, None])
                    return value

                llr_first = None
                if args.decode_feedback_planes > 0:
                    # PASS ONE WITH THE FEEDBACK CHANNELS BLANK: the shared weights see the same input the
                    # contract feeds today, so the first pass is exactly the model that already exists.
                    blank = tf.zeros_like(x[..., :args.decode_feedback_planes])
                    first = model(tf.concat([x, blank], axis=-1), training=training)
                    llr_first = head_llr(first)
                    if "code" in targets:
                        # THE DECODER'S EXTRINSIC, PLACED BACK WHERE THE GATHER TOOK THE LLR FROM.
                        feedback = CL.tf_decode_feedback(
                            llr_first, targets["code"], planes=args.decode_feedback_planes,
                            scale=args.decode_feedback_scale, detach=args.decode_feedback_detach,
                            iterations=args.code_loss_iterations)
                        # PASS TWO, SAME WEIGHTS, WITH THE CODE'S OWN CONSTRAINT IN THE INPUT.
                        outputs = model(tf.concat([x, feedback], axis=-1), training=training)
                    else:
                        # No decodable sample in this batch: the second pass would see zeros, so reuse the first
                        # one's heads instead of paying for an identical forward.
                        outputs = first
                else:
                    outputs = model(x, training=training)
                llr = head_llr(outputs)
                llr_mask = targets["llr_weights"]
                if training and (args.snr_weight > 0.0 or args.width_weight > 0.0):
                    # THE WEIGHTING APPLIES TO TRAINING ONLY. Validation reports the unweighted loss, so a weighted run stays
                    # comparable with every earlier one and the number in the log still means the same thing.
                    llr_mask = llr_mask * targets["w_snr"][:, None, None]
                # ★ PER-TB (PER-TRANSPORT-BLOCK) OBJECTIVE. The batch mean hides a fatal asymmetry: delivered bits are
                # per-TB all-or-nothing (CRC is the judge), so one undecodable TB is not compensated by a hundred easy
                # ones -- yet a bit average can improve while exactly that TB stays bad. `--tb-focus weight` gives a
                # TB near the decodability edge (mean BCE > tau) up to 1+lambda times the pull; `hinge` adds a
                # relu(BCE - tau) penalty instead. The base shape of the objective is unchanged, so this is one knob.
                def llr_term(value):
                    """The LLR head's BCE, optionally reduced per TB instead of per bit."""
                    if training and (args.tb_focus in ("weight", "hinge")):
                        bce_tb, bits_tb = L.tf_bce_per_sample(value, targets["llr_shape"], llr_mask,
                                                              norm=args.loss_norm)
                        if args.tb_focus == "weight":
                            focus = L.tf_tb_focus_weights(bce_tb, bits_tb, args.tb_tau, args.tb_sigma,
                                                          args.tb_lambda, bit_weighted=(args.tb_norm == "bits"))
                            focused = (tf.reduce_sum(focus * bce_tb)
                                       / tf.maximum(tf.reduce_sum(focus), 1e-12))
                            return focused, bce_tb, bits_tb
                        base = L.tf_bce_loss(value, targets["llr_shape"], llr_mask, norm=args.loss_norm)
                        # The hinge's expected penalty is per DELIVERED BIT by default, so it is weighted by the TB's
                        # bit count; `--tb-norm tb` is the equal-per-TB ablation.
                        base_w = (tf.cast(bits_tb, tf.float32) if (args.tb_norm == "bits")
                                  else tf.ones_like(bits_tb))
                        base_w = tf.where(bits_tb > 0.0, base_w, tf.zeros_like(base_w))
                        hinge = (tf.reduce_sum(tf.nn.relu(bce_tb - args.tb_tau) * base_w)
                                 / tf.maximum(tf.reduce_sum(base_w), 1.0))
                        return base + args.tb_lambda * hinge, bce_tb, bits_tb
                    return L.tf_bce_loss(value, targets["llr_shape"], llr_mask, norm=args.loss_norm), None, None

                terms = {}
                terms["llr"], tb_bce, tb_bits = llr_term(llr)
                if tb_bce is not None:
                    # The fraction of TBs above the edge is the calibration signal for tau: a run whose fraction sits
                    # at 0 or 1 is not focused on the marginal TBs, it is training the whole distribution or nothing.
                    tb_valid = tf.cast(tb_bits > 0.0, tf.float32)
                    terms["tb_frac"] = (tf.reduce_sum(tf.cast(tb_bce > args.tb_tau, tf.float32) * tb_valid)
                                        / tf.maximum(tf.reduce_sum(tb_valid), 1.0))
                if llr_first is not None:
                    # DEEP SUPERVISION ON THE FIRST PASS. Without it the first pass only learns through the
                    # decoder's extrinsic path, which is a weak and indirect signal at the start; with it, both
                    # passes are fitted to the genie LLRs and the second one learns what to ADD from the code.
                    terms["llr_first"], _, _ = llr_term(llr_first)
                if "code" in targets:
                    # The decoder's own verdict, differentiated: the a-posteriori LLRs of the real LDPC
                    # code, compared with the bits that were transmitted. The gate is zero until
                    # --code-loss-from, so the term's SHAPE never changes across epochs.
                    code_gate = targets.get("code_gate", 1.0)
                    if training and (args.tb_focus == "code"):
                        # ★ PER-CODEWORD HINGE. This is the closest cheap objective to "can this TB decode":
                        # the per-sample value is the BCE AFTER min-sum, so a codeword the decoder cannot fix
                        # dominates the mean. The base term stays the plain mean; the hinge adds lambda x
                        # relu(value - tau), and tb_frac then reports the codewords above tau.
                        code_tb = CL.tf_code_bce_per_sample(llr, targets["code"], args.code_loss_iterations)
                        if code_tb.shape[0] > 0:
                            terms["code"] = (tf.reduce_mean(code_tb)
                                             + args.tb_lambda * tf.reduce_mean(
                                                 tf.nn.relu(code_tb - args.tb_tau))) * code_gate
                            terms["tb_frac"] = tf.reduce_mean(
                                tf.cast(code_tb > args.tb_tau, tf.float32))
                        else:
                            terms["code"] = tf.constant(0.0, dtype=tf.float32) * code_gate
                    else:
                        terms["code"] = (CL.tf_code_bce(llr, targets["code"], args.code_loss_iterations)
                                         * code_gate)
                if not args.no_aux:
                    # THE NOISE HEAD IS ALWAYS IN WHEN aux_heads IS (design section 22.2): it is what scales the logits
                    # into the LLRs the chain quantises, so it is trained even in the bundle that dropped the reporting
                    # heads. The channel and DM-RS heads are read only when the graph carries them.
                    if "ch_est" in outputs:
                        ch = tf.reshape(tf.cast(outputs["ch_est"], tf.float32),
                                        (-1, D3.NOF_SUBCARRIERS, 2 * NOF_SYMBOLS))
                        terms["ch_est"] = L.tf_nmse(
                            tf.complex(ch[:, :, 0::2], ch[:, :, 1::2]),
                            tf.complex(targets["ch"][:, :, :, 0], targets["ch"][:, :, :, 1]),
                            targets["ch_weights"])
                    if "sym_est" in outputs:
                        se = tf.reshape(tf.cast(outputs["sym_est"], tf.float32),
                                        (-1, D3.NOF_SUBCARRIERS, NOF_SYMBOLS, 2))
                        err = tf.reduce_sum((se - targets["sym"]) ** 2, axis=-1)
                        terms["sym_est"] = (tf.reduce_sum(err * targets["sym_weights"])
                                            / tf.maximum(tf.reduce_sum(targets["sym_weights"]), 1.0))
                    noise = tf.reshape(tf.cast(outputs["post_eq_noise"], tf.float32),
                                       (-1, D3.NOF_SUBCARRIERS, NOF_SYMBOLS))
                    error = (noise - targets["noise"]) ** 2
                    terms["post_eq_noise"] = (tf.reduce_sum(error * targets["noise_weights"])
                                              / tf.maximum(tf.reduce_sum(targets["noise_weights"]), 1.0))
                    if "dmrs_noise" in outputs:
                        dmrs = tf.reshape(tf.cast(outputs["dmrs_noise"], tf.float32), (-1,))
                        terms["dmrs_noise"] = tf.reduce_mean((dmrs - targets["dmrs_noise"]) ** 2)
                # A TERM WITHOUT A WEIGHT IS A DIAGNOSTIC, NOT PART OF THE OBJECTIVE (`tb_frac` is one such term).
                total = sum(weights[name] * terms[name] for name in terms if name in weights)
            if training:
                gradients = tape.gradient(total, model.trainable_variables)
                optimizer.apply_gradients(zip(gradients, model.trainable_variables))
            return total, terms, llr
        return compiled

    _step_state = {"fn": compile_step(args.jit), "jit": bool(args.jit), "ran": False}

    def step(x, targets, training):
        """One training or evaluation step, degrading an unusable XLA compilation ONCE.

        THE DEGRADATION IS MACOS-ONLY AND HAPPENS BEFORE ANY STEP HAS SUCCEEDED, so there is no optimizer state
        that could have been half-applied when it happens. On Linux the first call is the compiled function and a
        failure there raises exactly as it always did -- that path is not allowed to change how a CUDA run fails.
        """
        try:
            result = _step_state["fn"](x, targets, training)
        except Exception as first:  # noqa: BLE001 - an XLA compile failure surfaces in many forms
            if _step_state["ran"] or not (IS_DARWIN and _step_state["jit"]):
                raise
            print(f"platform: the XLA step failed on its first call ({type(first).__name__}: {first}); "
                  f"rebuilding it without XLA", flush=True)
            _step_state["fn"] = compile_step(False)
            _step_state["jit"] = False
            try:
                result = _step_state["fn"](x, targets, training)
            except Exception as second:  # noqa: BLE001 - report both: the first is the cause
                raise second from first
        _step_state["ran"] = True
        return result

    # The gather rule follows the MODEL: a conditioned head carries every modulation in one stride-8 layout, so
    # the LLRs it produces must be gathered with that layout rather than with the reception's own Qm.
    GATHER = D3.llr_gather_cond if getattr(val, "cond", False) else D3.llr_gather

    def snr_weights(samples):
        """The per-sample weight of `--snr-weight` for one batch (see `threshold_weights`).

        Kept as a closure because it is the one place that knows which flag values apply; the arithmetic and its
        explanation live in the module-level function, so it can be checked without building a model.
        """
        return threshold_weights(samples, args.snr_weight, args.snr_sigma, args.snr_center,
                                 args.width_weight, args.width_max)

    # ★ WHICH TARGETS THE GRAPH ACTUALLY READS. `step` reads a target only when the model carries the head that
    # consumes it, so a run without `--sym-aux` was stacking and copying a 612 x 14 x 2 symbol plane for every
    # batch, and a run with `--no-reporting-heads` was copying the channel plane, both of them tensors the loss
    # never looked at. The keys are the MODEL's own output dict keys, which is exactly what `step` tests. If the
    # model is not returning a dict -- it always is here, both layouts build one -- every target is provided, so a
    # future graph cannot silently lose one.
    head_keys = set(model.output) if isinstance(model.output, dict) else None
    read_ch = (head_keys is None) or ("ch_est" in head_keys)
    read_sym = (head_keys is None) or ("sym_est" in head_keys)
    read_dmrs = (head_keys is None) or ("dmrs_noise" in head_keys)
    read_noise = not args.no_aux

    # WHICH BATCHES CARRY THE CODE LOSS. The term is applied from `--code-loss-from` onwards and only
    # during training; validation must stay comparable with every earlier run, so `evaluate` turns it off.
    code_state = {"on": False, "active": False, "next_row": 0}

    def tensors(samples):
        """One batch's device tensors: the input plane, and exactly the targets the step reads.

        MEASURED BEFORE DECIDING TO LEAVE IT SYNCHRONOUS. On an M4 Pro, batch 16, the c32 recipe, the seven
        targets below cost 0.37 ms to stack and another 0.37 ms to convert -- 0.74 ms against a 199 ms step,
        0.37% -- because the payload is 19 MB and the machine moves that in a fraction of a millisecond. A
        background packer would therefore buy well under one percent while adding a second thread that touches
        TensorFlow (which is where the Metal plugin has been observed to be fragile) and a queue whose failure
        modes would have to be got exactly right. It is not worth that, so the packing stays on the caller's
        thread and this docstring records why. Moving the numpy half of it into the loader threads was measured
        at 0.37 ms and rejected for the same reason.

        `stack` already avoids the redundant float32 copy. The conditional keys avoid a second kind of waste: a
        host-side stack plus `tf.constant` plus a device copy for every plane whose head this graph does not have.
        """
        stacked = tf.constant(stack(samples, "x"))
        targets = {
            "llr_shape": tf.constant(stack(samples, "llr_shape")),
            "llr_weights": tf.constant(stack(samples, "llr_weights")),
            "scale": tf.constant(stack(samples, "scale")),
        }
        if read_ch:
            targets["ch"] = tf.constant(stack(samples, "ch"))
            targets["ch_weights"] = tf.constant(stack(samples, "ch_weights"))
        if read_sym:
            targets["sym"] = tf.constant(stack(samples, "sym"))
            targets["sym_weights"] = tf.constant(stack(samples, "sym_weights"))
        if read_noise:
            targets["noise"] = tf.constant(stack(samples, "noise"))
            targets["noise_weights"] = tf.constant(stack(samples, "noise_weights"))
        if read_dmrs:
            targets["dmrs_noise"] = tf.constant(stack(samples, "dmrs_noise"))
        if args.snr_weight > 0.0 or args.width_weight > 0.0:
            # THE THRESHOLD WEIGHT, one number per sample. Only the training trace reads it, and only when the
            # weighting is on, so an unweighted run no longer builds a vector of ones per batch either. A weighted
            # run gets exactly the vector it always got.
            targets["w_snr"] = tf.constant(np.asarray(snr_weights(samples), dtype=np.float32))
        if code_state["on"]:
            # A FEW SAMPLES PER BATCH CARRY THE DECODER. The term is expensive per sample (a dense
            # (46, 68, 384) min-sum over k iterations) and it is a regulariser on top of the LLR fit, not a
            # replacement for it, so a few samples out of the batch are what the gradient needs. The
            # cursor rotates so every position of every batch eventually contributes.
            chosen = []
            for offset in range(len(samples)):
                row = (code_state["next_row"] + offset) % len(samples)
                prepared = CL.prepare(train, int(samples[row]["index"]), row=row)
                if prepared is not None:
                    chosen.append(prepared)
                if len(chosen) >= max(1, args.code_loss_samples):
                    break
            code_state["next_row"] = (code_state["next_row"] + len(chosen) + 1) % max(1, len(samples))
            # A FIXED LEADING DIMENSION, OR EVERY BATCH RECOMPILES. How many candidates turn out to be decodable
            # varies from batch to batch (a multi-codeblock TB or a retransmission with little systematic data is
            # skipped), so `chosen` could hold one sample or two -- and each count is a different shape for the
            # code targets, which makes tf.function retrace the whole step. On a Pascal card one retrace costs
            # minutes, which is how a run ends up spending an hour on its first epoch. Padding with the empty
            # target keeps the shape at exactly --code-loss-samples.
            while len(chosen) < max(1, args.code_loss_samples):
                chosen.append(CL.null_prepared(0))
            if chosen:
                targets["code"] = CL.stack_prepared(chosen)
                # THE GATE, NOT A DIFFERENT GRAPH: --code-loss-from must not change the compiled signature.
                targets["code_gate"] = tf.constant(1.0 if code_state["active"] else 0.0)
        return stacked, targets

    def perfect_llr(sample):
        """The LLRs a perfect model would emit, from the contract's label plane.

        The label is `1 - b` and a positive LLR means bit 0, so `(2 * label - 1) * large` is the
        ideal LLR on every channel that carries a coded bit.
        """
        return (2.0 * sample["llr_shape"] - 1.0) * LD.KNOWN_LLR

    def coded_rate(samples, use_perfect):
        """The coded BLER of one batch of samples, capped by `--bler-samples`."""
        bler = CodedBler(val)
        for row, sample in enumerate(samples):
            index = int(sample["index"])
            plane = perfect_llr(sample) if use_perfect else sample["llr_prediction"]
            bler.add(index, GATHER(plane, val.allocation_of(index),
                                          val.dmrs_symbols_of(index), val.modulation_of(index),
                                          val.uci_of(index)))
        return bler.rate()

    if args.bler_check:
        bler = CodedBler(val)
        checked = 0
        for samples in val.epoch(args.batch):
            for index_sample in range(len(samples)):
                if checked >= max(1, min(args.bler_samples, 8)):
                    break
                index = int(samples[index_sample]["index"])
                bler.add(index, GATHER(perfect_llr(samples[index_sample]),
                                              val.allocation_of(index), val.dmrs_symbols_of(index),
                                              val.modulation_of(index), val.uci_of(index)))
                checked += 1
            break
        print(f"coded BLER on perfect LLRs: {bler.summary()}")
        assert bler.blocks > 0, "no decodable block in the validation set"
        assert bler.rate() == 0.0, (
            "the metric cannot reach zero, so it would never accept a good model")
        return 0

    # THE GROUPING THE GLOBAL LOSS CANNOT SEE. A reception is delivered or lost as a whole transport block, near a decoder
    # threshold that depends on its modulation and block size; averaging bit-cross-entropy over every sample hides both the
    # threshold and the size. These bands are the ones the probe already uses to report delivered bits, so a group here is
    # directly comparable with a row there.
    def snr_band(snr):
        for edge, name in ((10.0, "<=10"), (16.0, "10-16"), (20.0, "16-20"),
                           (24.0, "20-24"), (27.0, "24-27")):
            if snr < edge:
                return name
        return ">27"

    def tb_band(bits):
        for edge, name in ((512, "<512b"), (2048, "512-2k"), (4096, "2k-4k")):
            if bits < edge:
                return name
        return ">=4k"

    def group_of(index):
        return (val.modulation_of(index), snr_band(float(val.data["snr_nominal"][index])),
                tb_band(int(val.data["nof_tb_bits"][index])))

    # THE VALIDATION BATCHES COME FROM THE SAME PIPELINE, ON MACOS. `evaluate` is bound by host work once the decode
    # is switched off (a numpy cross-entropy over every element of the batch), and building its batches serially
    # leaves the device idle for exactly as long as the training loop's serial loop did. On Linux the loader stays
    # serial here, as it always was: this pass is not where the reference box was measured.
    val_workers, val_prefetch = (workers, prefetch) if IS_DARWIN else (0, 0)
    # THE LOW-SNR BAND IS ONLY MEASURED WHEN IT CAN DECIDE SOMETHING. `val_band` exists for
    # `--select-on band`; every other selection reads the validation loss and never looks at it, so the per-row
    # `decode_metrics` calls that build it were pure cost -- one `np.sign` plus two boolean masks over a
    # 612 x 112 slice, per ROW, per batch. With `--select-on val` (the default), `use_bler=False` and
    # `--group-report 0`, `evaluate` now reads each tensor exactly once and slices nothing.
    want_band = (args.select_on == "band")

    def evaluate(use_bler):
        # THE CODE LOSS IS A TRAINING TERM ONLY. Validation keeps the plain LLR objective so the epoch line stays
        # comparable with every earlier run, and the decoder is measured there by `--bler-samples` instead.
        code_before = code_state["on"]
        code_state["on"] = False
        totals, errors, magnitudes, band_ber = [], [], [], []
        groups = {}          # (modulation, snr band, tb band) -> [sum bce, sum bits, samples]
        bler = CodedBler(val) if use_bler else None
        decoded = 0
        for samples in val.epoch(args.batch, val_workers, val_prefetch):
            x, targets = tensors(samples)
            total, _, llr = step(x, targets, training=False)
            # ★ ONE DEVICE-TO-HOST COPY PER TENSOR PER BATCH. This loop used to call `llr.numpy()` up to four times a
            # batch and `targets[...].numpy()` once per ROW, so a batch of eight paid some thirty synchronisations to
            # read the same six arrays. The three below are those arrays, read once; every metric that follows
            # consumes them, and `decode_metrics` is called with slices of them, which are views.
            llr_host = llr.numpy()
            labels_host = targets["llr_shape"].numpy()
            weights_host = targets["llr_weights"].numpy()
            ber, mag = decode_metrics(llr_host, labels_host, weights_host)
            # The synchronisation here is not extra work: `llr_host` above already drained the device, so reading the
            # scalar costs nothing. It is kept in float() because the epoch's validation loss is the mean of these
            # exact float32 values, and it has to keep being that.
            totals.append(float(total))
            errors.append(ber)
            magnitudes.append(mag)
            # PER-ROW, SO EACH GROUP'S SUM AND BIT COUNT CAN BE ACCUMULATED (--group-report): a group is (Qm, SNR
            # band, TB size) and its cross-entropy is only meaningful if the rows are grouped before being summed.
            # The low-SNR band's per-row BER, the quantity the gates measure (design section 19.438), follows below
            # under `want_band`; the validation loss is a different objective that can peak at a different epoch.
            if args.group_report > 0:
                scale = targets["scale"].numpy()
                # THE SCALE IS APPLIED A SECOND TIME HERE, AND THAT IS KEPT. `step` already returns the LLRs
                # multiplied by `scale` (that is what the loss sees), so these group cross-entropies are on a
                # squared scale while `decode_metrics` above uses the once-scaled values. It is reported verbatim
                # because the group report is part of recorded runs' logs: correcting it here would silently make
                # two runs' reports incomparable, which is a decision for whoever reads those logs, not for this
                # rewrite. Flagged, not altered.
                scaled = llr_host * scale.reshape((-1,) + (1,) * (llr_host.ndim - 1))
                # The same stable form `depth3_loss.bce_loss` uses, kept per row so the sum and the bit count can be
                # accumulated per group instead of collapsed into one number.
                per_entry = (np.maximum(scaled, 0.0) - scaled * labels_host
                             + np.log1p(np.exp(-np.abs(scaled))))
                for row in range(llr_host.shape[0]):
                    w = weights_host[row]
                    total_w = float(w.sum())
                    if total_w <= 0.0:
                        continue
                    key = group_of(int(samples[row]["index"]))
                    slot = groups.setdefault(key, [0.0, 0.0, 0])
                    slot[0] += float((per_entry[row] * w).sum())
                    slot[1] += total_w
                    slot[2] += 1
            if want_band:
                for row in range(llr_host.shape[0]):
                    row_ber, _ = decode_metrics(llr_host[row:row + 1], labels_host[row:row + 1],
                                                weights_host[row:row + 1])
                    index = int(samples[row]["index"])
                    band_ber.append((float(val.data["snr_nominal"][index]), row_ber))
            if bler is not None and decoded < args.bler_samples:
                for row in range(llr_host.shape[0]):
                    if decoded >= args.bler_samples:
                        break
                    index = int(samples[row]["index"])
                    # THE SAME UCI THE LABEL USED. `label_plane` excludes the elements uplink control
                    # occupies, which is why a UCI-bearing sample's recorded `nof_bits` is smaller than
                    # the allocation's element count -- 6880 against 6912, exactly the difference that
                    # crashed a sixty-epoch run at its first decode. The training path has always passed
                    # `uci` here; this evaluation path did not, so it gathered the control elements as if
                    # they carried data and then compared the result against a count that excluded them.
                    gathered = GATHER(llr_host[row], val.allocation_of(index),
                                             val.dmrs_symbols_of(index), val.modulation_of(index),
                                             val.uci_of(index))
                    bler.add(index, gathered)
                    decoded += 1
        low = [b for snr, b in band_ber if np.isfinite(snr) and snr <= 10.0]
        # `band_ber` is empty when the band was not asked for, which yields the same nan the old code produced
        # when the validation set had no row at or below 10 dB. `chosen` only reads it under `--select-on band`.
        band = float(np.mean(low)) if low else float("nan")
        code_state["on"] = code_before
        return (float(np.mean(totals)), float(np.mean(errors)), float(np.mean(magnitudes)),
                bler.rate() if bler is not None else float("nan"),
                bler.skipped if bler is not None else 0, band, groups)

    os.makedirs(args.out, exist_ok=True)
    history = []
    best = np.inf
    # WHETHER A BEST CHECKPOINT EVER REACHED DISK. `--select-on none` (and a `--select-on band` whose band is nan)
    # leaves `best` at inf and never saves one, so the closing line has to know the difference between "nothing was
    # written" and "wrote it" -- measured 2026-11-24 on a `--select-on none` run whose directory held no
    # `depth3_best.keras` while the log claimed it did.
    best_written = False
    epochs_without_improvement = 0
    start_epoch = 1
    # RESUME, BECAUSE A MULTI-DAY RUN MUST NOT RESTART FROM ZERO. The model is saved every epoch, and what comes back is
    # the WEIGHTS, the learning-rate schedule position (set from the epoch number), the best value and the patience
    # counter. The shuffle order comes back too: `Batches` advances one generator per epoch, so it is replayed from
    # the seed and checked against the generator state the state file records. So does the optimizer's own state,
    # which the state file carries as base64 float32 (the model is never compiled, so Keras writes only
    # `metadata.json`, `config.json` and `model.weights.h5` into the .keras file and no optimizer state with them).
    # With the weights, the order and the optimizer state restored, a resumed run is the trajectory of an
    # uninterrupted one. Without resume at all an
    # eleven-day run costs eleven days again after a power cut, which is the failure a long training on a machine that
    # is not a data centre will actually meet.
    saved_rng = None
    saved_optimizer = None
    saved_code_row = None
    if args.resume:
        state_path = os.path.join(args.out, "resume.json")
        state = None
        weights_name = "depth3_last.keras"
        if os.path.exists(state_path):
            state = json.load(open(state_path))
            weights_name = state.get("weights", "depth3_last.keras")
        # ★ THE STATE NAMES THE WEIGHTS FILE, AND THAT NAME IS EPOCH-STAMPED (`depth3_last_e0013.keras`). Writing
        # the weights under a fresh name and then replacing the state file closes the window in which a crash could
        # leave the weights one epoch ahead of the state: an older state still names its own file, which is kept
        # until the new state is on disk. `depth3_last.keras` is a hard link to the current file for the tools and
        # habits that expect the familiar name.
        last_path = os.path.join(args.out, weights_name)
        if state is not None and not os.path.exists(last_path):
            fallback = os.path.join(args.out, "depth3_last.keras")
            if os.path.exists(fallback):
                print(f"  resume: {weights_name} is missing; using depth3_last.keras instead")
                last_path = fallback
        if os.path.exists(last_path) and state is not None:
            # A RESUME MUST BE ABLE TO LOAD ITS OWN CHECKPOINT. A bare `load_model` failed with "Could not locate
            # class 'MaskedSmooth'"/'FoldedScaleConv' on the runs that use them, and the resume died before the
            # epoch that would have continued it. The three classes are named once, in `CUSTOM_OBJECTS`, which the
            # `--export-only` path uses too, so the two loaders cannot disagree about what a checkpoint contains.
            model = tf.keras.models.load_model(last_path, compile=False,
                                               custom_objects=CUSTOM_OBJECTS)
            saved_rng = state.get("rng")
            saved_optimizer = state.get("optimizer")
            saved_code_row = state.get("code_next_row")
            start_epoch = int(state.get("epoch", 1)) + 1
            best = float(state.get("best", best))
            epochs_without_improvement = int(state.get("since", 0))
            # Older checkpoints predate the history being carried here, so fall back to the finished
            # history.json when one exists -- a resumed run must never quietly lose the epochs it already ran.
            history = list(state.get("history", []))
            if not history:
                done_path = os.path.join(args.out, "history.json")
                if os.path.exists(done_path):
                    try:
                        history = list(json.load(open(done_path)).get("history", []))
                    except (OSError, ValueError, json.JSONDecodeError):
                        history = []
            # THE HISTORY IS THE RECORD, SO IT SETTLES AN INTERRUPTED STATE. Until 2026-11-03 the state was
            # written before the best-model decision, so `best` and `since` lag one decision; loading that
            # blindly would let the next epoch treat a worse value as an improvement and overwrite the best
            # checkpoint. Both numbers are recomputable exactly from the history: the best is its minimum and
            # the counter is the distance to the epoch that produced it.
            measured = [(position, float(entry["val"])) for position, entry in enumerate(history)
                        if np.isfinite(float(entry["val"]))]
            if measured:
                position, value = min(measured, key=lambda pair: pair[1])
                if value != best:
                    print(f"  resume state said best {best:.5f}; the history's minimum is {value:.5f} "
                          f"at epoch {history[position]['epoch']} -- using the history")
                best = value
                epochs_without_improvement = len(history) - 1 - position
            print(f"resumed from {last_path}: next epoch {start_epoch}, best {best:.5f}, "
                  f"{epochs_without_improvement} epoch(s) without improvement, "
                  f"{len(history)} earlier epoch(s) of history carried over")
        else:
            print("no checkpoint to resume from; starting fresh")
    # ★ THE EPOCH'S PERMUTATION IS STATE TOO. `Batches` seeds one generator and reshuffles `self.order` once per
    # epoch, so the order a resumed run has to feed is the one an uninterrupted run reaches after `start_epoch - 1`
    # shuffles. Replaying them costs one O(N) pass per epoch already trained (milliseconds) and needs no O(N) array
    # in the JSON. The recorded generator state is checked against the replay: a mismatch means the shuffle order
    # changed between versions, and continuing would silently alter the trajectory.
    train.fast_forward(start_epoch - 1)
    if saved_rng is not None and saved_rng != train.rng_state():
        print("  resume: the recorded shuffle state differs from the replayed one; the epoch order will not match "
              "an uninterrupted run's")
    # ★ ADAM'S MOMENTS, FROM THE STATE FILE. The optimizer is built first because its slots appear only once it
    # knows its variables; without this a resumed run restarts both moment estimates at zero and is not the same
    # trajectory as an uninterrupted one.
    if saved_optimizer is not None:
        optimizer.build(list(model.trainable_variables))
        _restored = restore_optimizer_state(optimizer, saved_optimizer)
        print(f"  resume: optimizer state restored for {_restored} variable(s) of {len(saved_optimizer)} recorded")
    if saved_code_row is not None:
        # The decoder-in-the-loop loss picks its samples with a cursor; it is state only when that loss is on.
        code_state["next_row"] = int(saved_code_row)
    started = time.time()
    # Seeded before the loop so the state written at the END of an epoch always has a value to record,
    # even if the loop is entered with a control file that cannot be read: the variables are re-read
    # every epoch, but the write must not depend on that read having happened.
    patience_now, min_delta_now, control_src = float(args.patience), float(args.min_delta), "argv"
    # ★ A DECAYED LEARNING RATE MAKES THE END OF TRAINING TIGHT. With a constant rate the model keeps wandering in a
    # ball, and consecutive checkpoints differ by several percentage points of delivered bits (measured: 4.0 pp within
    # one run). A cosine decay shrinks that ball towards the end, so the final epochs are close to each other -- which
    # is exactly the condition the tail weight-averaging (SWA) needs to work.
    #
    # It is computed FROM THE EPOCH NUMBER rather than from a step counter, so a resumed run picks the schedule up
    # where it left off instead of restarting the decay from the top.
    lr_min = args.lr_min if args.lr_min is not None else args.lr / 10.0
    def learning_rate_for(ep):
        if args.lr_decay == "none":
            return args.lr
        first = max(1, args.lr_decay_from)
        span = max(1, args.epochs - first)
        frac = min(1.0, max(0.0, (ep - first) / span))
        return lr_min + 0.5 * (args.lr - lr_min) * (1.0 + math.cos(math.pi * frac))

    for epoch in range(start_epoch, args.epochs + 1):
        if args.lr_decay != "none":
            optimizer.learning_rate.assign(learning_rate_for(epoch))
            # The rate is part of the run's identity: a reader of the log must be able to tell a decayed epoch from a
            # constant one without reproducing the schedule by hand.
            if epoch == start_epoch or epoch % max(1, args.epochs // 20) == 0 or epoch == args.epochs:
                print(f"  lr {float(optimizer.learning_rate):.6g} (cosine, from epoch {args.lr_decay_from})", flush=True)
        # ★ NO HOST SYNCHRONISATION PER BATCH. `float(total)` is a device-to-host copy AND a full synchronisation:
        # it waits until every op the device has queued -- the whole step -- has finished, so the host cannot run
        # ahead into the next batch. On the CUDA box this loop left the card at 47% utilisation, and a Metal queue
        # stalls the same way. The per-batch means are collected as device scalars and read back once every
        # `LOSS_ACCUMULATION` batches (one `tf.stack` plus one copy), which bounds both the synchronisations and
        # the tensors held alive; the list below is then exactly what the synchronous form appended, element for
        # element, so `np.mean(losses)` -- and the history, the snapshots and every number derived from them -- is
        # unchanged. A float32 running SUM would not be: eight thousand additions at magnitude 2 lose the fifth
        # decimal, which is the precision the epoch line prints.
        losses, pending = [], []
        # TWO STATES, BECAUSE THE FEEDBACK NEEDS THE TARGETS BEFORE THE TERM IS SWITCHED ON. `on` says the
        # batch must carry the decoder targets (the feedback needs them from its first epoch, or the compiled
        # step would see a different target dict); `active` says the code BCE itself is in the objective.
        code_state["on"] = bool(args.code_loss_weight > 0.0 or args.decode_feedback_planes > 0)
        code_state["active"] = bool(epoch >= args.code_loss_from)
        # THE CODE TERM IS AVERAGED OVER THE EPOCH, ON THE DEVICE. Printing the last batch's value was a
        # single noisy sample: the same run reported 0.13, 0.22, 0.003, 0.17 and 0.00000 on consecutive
        # epoch lines, because each batch draws different receptions. The accumulation is tensors all the way,
        # so the one host synchronisation per epoch is unchanged.
        code_total = None
        code_batches = 0
        # The fraction of TBs above the per-TB decodability edge, averaged over the epoch. It is the calibration
        # signal for --tb-tau: a run whose fraction sits at 0 or 1 is not focusing on marginal TBs.
        tb_total = None
        tb_batches = 0
        for samples in train.epoch(args.batch, workers, prefetch):
            x, targets = tensors(samples)
            total, step_terms, _ = step(x, targets, training=True)
            if "code" in step_terms:
                code_total = (step_terms["code"] if code_total is None
                              else code_total + step_terms["code"])
                code_batches += 1
            if "tb_frac" in step_terms:
                tb_total = step_terms["tb_frac"] if tb_total is None else tb_total + step_terms["tb_frac"]
                tb_batches += 1
            pending.append(total)
            if len(pending) == LOSS_ACCUMULATION:
                losses.extend(float(value) for value in tf.stack(pending).numpy())
                pending = []
        if pending:
            losses.extend(float(value) for value in tf.stack(pending).numpy())
        # ★ VAL IS OPTIONAL. It has failed as a selector ten times over (>=10 recorded inversions between val and
        # delivered bits), and the deployment decision is now made by averaging the tail weights, which needs no
        # metric at all. `--no-val` therefore skips the pass; the run keeps only the train loss and, if asked, a
        # periodic health check via `--monitor-every`.
        monitored = (not args.no_val) or (args.monitor_every > 0 and
                                          (epoch % args.monitor_every == 0 or epoch == args.epochs))
        want_bler = args.bler_samples > 0 and (epoch % max(1, args.bler_every) == 0
                                               or epoch == args.epochs) and monitored
        if monitored:
            val_loss, val_ber, val_mag, val_bler, val_skipped, val_band, val_groups = evaluate(want_bler)
        else:
            val_loss, val_ber, val_mag, val_bler = float("nan"), float("nan"), float("nan"), float("nan")
            val_skipped, val_band, val_groups = 0, float("nan"), {}
        history.append({"epoch": epoch, "train": float(np.mean(losses)), "val": val_loss,
                        "val_ber": val_ber, "val_llr_mean": val_mag, "val_bler": val_bler,
                        "val_bler_skipped": val_skipped})
        code_last = None if code_total is None else code_total / max(code_batches, 1)
        if epoch == 1 or epoch % max(1, args.epochs // 20) == 0 or epoch == args.epochs:
            tb_note = ""
            if tb_batches:
                tb_note = f"  tb>tau {100.0 * float(tb_total) / tb_batches:5.1f}%"
            print(f"epoch {epoch:4d}  train {np.mean(losses):.5f}  val {val_loss:.5f}  "
                  f"uncoded BER {val_ber:.4f}  coded BLER {val_bler:.4f}  "
                  f"mean|LLR| {val_mag:6.1f}{tb_note}  ({time.time() - started:.0f}s)"
                  + (f"  code {float(code_last):.5f}" if code_last is not None else ""))
            # THE GROUPS THE AVERAGE HIDES. Printed on the same schedule as the epoch line, worst first, with the share of the
            # validation bits each group carries: a group at twice the global loss that holds two percent of the bits is noise
            # to fix, and one that holds twenty percent is the model. That distinction is what the global number cannot make.
            if args.group_report > 0 and val_groups:
                total_bits = sum(v[1] for v in val_groups.values())
                worst = sorted(val_groups.items(), key=lambda kv: -(kv[1][0] / max(kv[1][1], 1.0)))
                worst = [kv for kv in worst if kv[1][2] >= 2][:args.group_report]
                for (qm, snr_name, tb_name), (sum_bce, nbits, nsamples) in worst:
                    mean_bce = sum_bce / max(nbits, 1.0)
                    print(f"    group {str(qm):<7} {snr_name:<6} {tb_name:<7}"
                          f" bce {mean_bce:.5f}  x{nsamples:<4}  bits {nbits/total_bits*100:5.1f}%")
        # THE PATIENCE TRIGGER, the way the LDPC decoder has it (design section 19.437). The validation curve is flat
        # long before the epoch budget is spent -- E4's minimum is at epoch 18 of 40, and the remaining twenty-two epochs
        # are five-thousandths of noise. The trigger SNAPSHOTS what the run reached and keeps training; only
        # `--stop-on-early` ends the run there. The weights it keeps are the BEST ones, which the loop already tracks,
        # so the snapshot cannot be worse than the best so far.
        # WHAT "BEST" MEANS (design section 19.438): the validation loss by default, or -- with `--select-on band` -- the BER of
        # the low-SNR band, which is the quantity the acceptance gates measure. Choosing on the latter means the checkpoint kept
        # is the one the gates would have picked, so an early stop can no longer miss a later gate-optimal epoch.
        # THE WEIGHTS GO FIRST, THE STATE AFTER THE DECISION (2026-11-03), AND UNDER AN EPOCH-STAMPED NAME. The
        # state written below names this file, so the two are committed together: a crash in between leaves the
        # older state naming the older file, which is still on disk, instead of leaving the weights one epoch ahead
        # of the state they belong to.
        epoch_weights = os.path.join(args.out, f"depth3_last_e{epoch:04d}.keras")
        model.save(epoch_weights)
        # `--select-on none` keeps no best checkpoint: the tail average is the model, and a selection metric that
        # has been wrong ten times should not get a vote.
        chosen = (float("inf") if args.select_on == "none" else
                  val_band if (args.select_on == "band" and np.isfinite(val_band)) else val_loss)
        # THE TRIGGER'S TWO VARIABLES, RE-READ EVERY EPOCH (2026-11-03). A run that must be restarted to change
        # its patience cannot be used to find out what the patience should be: the restart costs the epochs
        # already spent and changes the noise the comparison would have to be made under. The file is optional
        # and its absence is not an error, so a run started without one behaves exactly as before.
        patience_now, min_delta_now, control_src = float(args.patience), float(args.min_delta), "argv"
        if args.control:
            try:
                with open(args.control) as _ctl:
                    _c = json.load(_ctl)
                if "patience" in _c:
                    patience_now = float(_c["patience"])
                if "min_delta" in _c:
                    min_delta_now = float(_c["min_delta"])
                control_src = "file"
            except (OSError, ValueError, json.JSONDecodeError) as _err:
                print(f"  WARNING: could not read {args.control} ({_err}); keeping the command-line values",
                      file=sys.stderr)
        history[-1]["patience"] = patience_now
        history[-1]["min_delta"] = min_delta_now
        if chosen < best - min_delta_now:
            best = chosen
            epochs_without_improvement = 0
            model.save(os.path.join(args.out, "depth3_best.keras"))
            best_written = True
        else:
            epochs_without_improvement += 1

        # THE RESUMABLE STATE, WRITTEN AFTER THE DECISION (2026-11-03). Until now it was written before it,
        # so the file always lagged one decision: a live run's best of epoch 13 was recorded as epoch 9's
        # value, and a crash-resume would have treated a WORSE epoch as an improvement and overwritten
        # `depth3_best.keras` -- the one file every measurement downstream reads.
        # THE HISTORY TRAVELS WITH IT. Without the list a resumed run starts empty and writes a history.json
        # holding only the epochs after the resume, and every snapshot it takes inherits the truncation.
        # THE STATE FILE IS REPLACED ATOMICALLY (write beside it, then rename), so a crash cannot leave a truncated
        # JSON behind; it is the commit point of the pair, since it names the weights file.
        _state_tmp = os.path.join(args.out, "resume.json.tmp")
        with open(_state_tmp, "w") as _state:
            json.dump({"epoch": epoch, "best": float(best),
                       "since": int(epochs_without_improvement),
                       "history": history,
                       "patience": patience_now, "min_delta": min_delta_now,
                       "control": control_src, "rng": train.rng_state(),
                       "optimizer": optimizer_state(optimizer),
                       "code_next_row": int(code_state["next_row"]),
                       "weights": os.path.basename(epoch_weights)}, _state)
        os.replace(_state_tmp, os.path.join(args.out, "resume.json"))
        # THE FAMILIAR NAME POINTS AT THE COMMITTED FILE: a hard link when the filesystem allows one, a copy
        # otherwise. Older epoch-stamped files are no longer named by any state and are removed.
        _last_link = os.path.join(args.out, "depth3_last.keras")
        try:
            if os.path.exists(_last_link):
                os.remove(_last_link)
            os.link(epoch_weights, _last_link)
        except OSError:
            shutil.copyfile(epoch_weights, _last_link)
        for _name in os.listdir(args.out):
            if (_name.startswith("depth3_last_e") and _name.endswith(".keras")
                    and _name != os.path.basename(epoch_weights)):
                try:
                    os.remove(os.path.join(args.out, _name))
                except OSError:
                    pass

        # ---- snapshots ----------------------------------------------------------------------------
        # `snapshot` writes the whole training site: the weights in the .keras, the optimizer state, the RNG state
        # and the history in the .json (a superset of resume.json, so a snapshot can seed a resume), the history up
        # to this
        # epoch, the trigger variables, and which of the two reasons produced it (`early_stop` or `periodic`).
        # A run that ends on the patience cannot answer "what would the next ten epochs have done", and that is
        # the question a recipe comparison asks -- so by default the trigger snapshots and continues.
        def snapshot(reason):
            snap_dir = os.path.join(args.out, "snapshots")
            os.makedirs(snap_dir, exist_ok=True)
            stem = os.path.join(snap_dir, f"epoch_{epoch:04d}_{reason}")
            model.save(stem + ".keras")
            with open(stem + ".json", "w") as _h:
                json.dump({"reason": reason, "epoch": epoch, "train": float(np.mean(losses)),
                           "val": val_loss, "val_ber": val_ber, "val_bler": val_bler,
                           "best": float(best), "since": int(epochs_without_improvement),
                           "patience": patience_now, "min_delta": min_delta_now,
                           "control": control_src, "select_on": args.select_on,
                           "rng": train.rng_state(), "optimizer": optimizer_state(optimizer),
                           "code_next_row": int(code_state["next_row"]),
                           "history": history}, _h, indent=1)
            return stem

        fired = (patience_now > 0) and (epochs_without_improvement >= patience_now)
        if fired:
            stem = snapshot("early_stop")
            print(f"TRIGGER at epoch {epoch}: no improvement for {int(epochs_without_improvement)} epoch(s) "
                  f"(patience {patience_now:g}, min_delta {min_delta_now:g}, from {control_src}); "
                  f"best {best:.5f}; snapshot {os.path.basename(stem)}.keras")
            if args.stop_on_early:
                break
            # CONTINUE, WITH THE COUNTER RESET. The next trigger needs a fresh run of unimproved epochs; leaving
            # the counter over the threshold would fire every epoch from here on.
            epochs_without_improvement = 0
        if (args.snapshot_every > 0) and (epoch % args.snapshot_every == 0) and not fired:
            stem = snapshot("periodic")
            print(f"  snapshot at epoch {epoch} ({os.path.basename(stem)}.keras)")

    with open(os.path.join(args.out, "history.json"), "w") as handle:
        json.dump({"history": history, "parameters": parameters,
                   "weights": weights, "scale": scale, "modulation": args.modulation}, handle,
                  indent=1)
    np.save(os.path.join(args.out, "val_llr_stats.npy"),
            np.array([[h["val_ber"], h["val_llr_mean"], h["val_bler"]] for h in history]))
    # THE CLOSING LINE MAY NOT CLAIM A FILE THAT WAS NOT WRITTEN, BUT ITS PREFIX STAYS VERBATIM. The only downstream
    # reader of this line is `work_tmp/tmp/finalize_conditioned.sh`, which waits for a last line matching
    # `*"best val loss"*` and then checks `[ -f .../depth3_best.keras ]` itself; keeping the prefix means a watcher
    # cannot hang, and dropping the false "wrote" clause means a human (or a log grep) cannot be misled either.
    if best_written:
        print(f"best val loss {best:.5f}; wrote {args.out}/depth3_best.keras and history.json")
    else:
        print(f"best val loss {best:.5f}; no best checkpoint kept (select-on {args.select_on}); "
              f"wrote {args.out}/history.json")

    # THE DECLARED RANGE. From the knob when given, otherwise from the training set itself: the 1st to 99th
    # percentile of `snr_nominal`, which is the range the reporting heads actually saw. The extremes are left out
    # on purpose -- a handful of samples at the very edge are not a domain, and declaring them would widen the
    # gate to receptions the model has essentially never met.
    snr_range = cli_snr_range(args)
    if snr_range is None and args.train:
        nominal = load_snr_nominal(args.train)
        # ONLY THE FINITE ENTRIES: one NaN poisons the percentile, and a bundle that declares 'nan,nan' is read by
        # the engine as "no range declared" -- the domain gate would be silently off (measured 2026-10-17, on the
        # first export of the final checkpoint).
        nominal = nominal[np.isfinite(nominal)]
        snr_range = (float(np.percentile(nominal, 1)), float(np.percentile(nominal, 99)))
        print(f"declared SNR range from the training set: {snr_range[0]:.2f} to {snr_range[1]:.2f} dB "
              f"(1st to 99th percentile of {nominal.size} sample(s))")

    # Export AFTER training, from the trained weights. Exporting first would produce a deployment
    # graph with random weights that passes every shape check, which is the kind of artifact that
    # reaches a receiver and produces plausible nonsense.
    if args.export_probe:
        model.load_weights(os.path.join(args.out, "depth3_best.keras"))
        export_deployment(model, qm, args.export_probe, cond=args.modcond, snr_range=snr_range,
                          sinr_cal=cli_sinr_cal(args))

    # THE NARROW-BAND BUCKETS, from the trained weights (model_network_design section 49).
    export_buckets(args, parser, source=model)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
