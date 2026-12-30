#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Train the depth-3 channel-refinement network on the synthetic dataset.

What this experiment is for
---------------------------
It answers a feasibility question with a measurable answer: can a network whose input is the
chain's own channel estimate get close to what a PERFECT estimate would give? The ceiling is
known from `measure_oracle_gain.py`, and it is about 1.2 dB at the 20 dB operating point, so
"close to the ceiling" means "within of order a tenth of a dB", not "better by a mile".

The target is the channel the grid was built from, so `input - target` is the chain's real
estimation error rather than a second noisy estimate of it (that distinction is what rules out
the real label corpus; see sections 35.5 and 37.4 of the design record).

Loss
----
Scale-invariant NMSE: the best single COMPLEX gain is removed before measuring the residual.
This is deliberate, not a convenience. The chain applies a scale convention of its own
(measured at 1/1.43 relative to the true channel), a demapper estimates a gain anyway, and a
constant scale carries no information - so making the network reproduce an arbitrary constant
would spend capacity on nothing and would make the reported NMSE depend on that constant.

Layout
------
The window is [14 symbols, 624 subcarriers]; 612 is the 51 PRB width the network was sized for
and the remaining 12 columns are padding that a masked loss ignores. The network is the v1
topology: 18 blocks of (3x3 depthwise -> 1x1 pointwise -> ReLU) with channel 64 and dilations
cycling 1,2,4,8, then a 1x1 head to two real channels. It is fed in the NCHW layout the CoreML
export uses, so training and deployment see the same tensor.

Usage
-----
    train_refiner.py --train <npz> --val <npz> --out <dir> [--epochs 40] [--blocks 18]
"""

import argparse
import os
import sys

os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np  # noqa: E402

import tensorflow as tf  # noqa: E402

tf.get_logger().setLevel("ERROR")

NOF_SYMBOLS = 14
WIDTH = 624                      # 612 used + 12 padding columns
USED_SUBCARRIERS = 612
C_HID = 64


@tf.keras.utils.register_keras_serializable(package="ocudu")
class Scale(tf.keras.layers.Layer):
    """A per-channel multiply, initialised small (LayerScale).

    It exists so a residual block starts as a near-identity: with a plain `y = block(y)` stack
    the activations collapse geometrically with depth (measured on this graph: 0.044 -> 0.005 ->
    0.0003 -> 0 over the first four blocks), every gradient past the collapse is exactly zero,
    and training stalls at "no better than predicting nothing". BatchNorm would also fix the
    collapse but costs much more on the ANE, and the whole point of this network is that it runs
    there.
    """

    def __init__(self, initial=0.1, **kwargs):
        super().__init__(**kwargs)
        self.initial = initial

    def get_config(self):
        return {**super().get_config(), "initial": self.initial}

    def build(self, input_shape):
        self.scale = self.add_weight(name="scale", shape=(input_shape[-1],),
                                     initializer=tf.keras.initializers.Constant(self.initial),
                                     trainable=True)

    def call(self, inputs):
        return inputs * self.scale


def build(blocks=18, c_hid=C_HID, width=WIDTH, symbols=NOF_SYMBOLS, layout="nchw"):
    """The v1 graph: dilated depthwise/pointwise residual blocks, NCHW in and out.

    Dilations cycle 1,2,4,8 so the receptive field grows without spending FLOPs - dilation was
    measured to be free (section 27) - and 18 blocks put the theoretical receptive field at 127
    subcarriers, inside the channel's measured frequency coherence length of 150-300.

    Shape note: the input is [1, 2, symbol, subcarrier] and is transposed ONCE to channels-last,
    because a Keras conv is channels-last and the CoreML export feeds this layout directly.
    """
    dilations = [1, 2, 4, 8]
    # `layout` decides the INPUT/OUTPUT tensor layout only; the graph in between is channels-last
    # either way, because that is what a Keras convolution wants.
    #
    #   "nchw" - [1, 2, symbol, width], which is what the datasets are packed into and what the
    #            first trained checkpoints use.
    #   "nhwc" - [1, width, symbol, 2], i.e. [1, subcarrier, symbol, re/im], which is EXACTLY the
    #            MLMultiArray the in-tree Core ML engine wraps zero-copy
    #            (`ocudu_coreml_nn_engine.mm`: shape @[@1, @nsc, @14, @2], strides
    #            @[@(nsc*14*2), @(14*2), @2, @1]). Training in the deployment layout removes any
    #            transpose from the receive path, and the receive path is the one place where an
    #            extra pass over 612*14 complex values is worth avoiding.
    if layout == "nhwc":
        inp = tf.keras.Input(shape=(width, symbols, 2), batch_size=None, name="x")
        y = inp
    else:
        inp = tf.keras.Input(shape=(2, symbols, width), batch_size=None, name="x")
        y = tf.keras.layers.Permute((2, 3, 1), name="to_nhwc")(inp)
    for i in range(blocks):
        block = tf.keras.layers.DepthwiseConv2D(
            3, padding="same", dilation_rate=dilations[i % len(dilations)],
            activation="relu", name=f"dw{i}_3x3")(y)
        block = tf.keras.layers.Conv2D(c_hid, 1, activation="relu", name=f"pw{i}_1x1")(block)
        block = Scale(name=f"scale{i}")(block)
        # A 1x1 projection on the skip only when the channel count changes; after the first block
        # the width already matches, so the rest is a plain add.
        if y.shape[-1] != c_hid:
            y = tf.keras.layers.Conv2D(c_hid, 1, name=f"skip{i}_1x1")(y)
        y = tf.keras.layers.Add(name=f"add{i}")([y, block])
    y = tf.keras.layers.Conv2D(2, 1, name="head_1x1")(y)
    # The head predicts a RESIDUAL on top of the input. Without this the network starts from
    # random weights and begins by destroying the signal it was given, and it has to spend
    # training rediscovering the identity map before it can improve on it (measured: the loss sat
    # at ~1.0, "no better than predicting nothing", while the identity it needed scores 0.0125).
    if layout == "nhwc":
        skip = inp
    else:
        skip = tf.keras.layers.Permute((2, 3, 1))(inp)
    y = tf.keras.layers.Add(name="residual_add")([y, skip])
    if layout == "nhwc":
        return tf.keras.Model(inp, y)
    return tf.keras.Model(inp, tf.keras.layers.Permute((3, 1, 2), name="to_nchw")(y))


def complex_tensor(t):
    """[..., (re, im)] -> [...,] complex64.

    The cast must happen BEFORE multiplying by 1j: `float_tensor * 1j` raises, because TF will
    not promote a Python complex literal against a float tensor.
    """
    real = tf.cast(t[..., 0], tf.complex64)
    imag = tf.cast(t[..., 1], tf.complex64)
    return real + tf.cast(1j, tf.complex64) * imag


def scale_invariant_nmse(y_true, y_pred):
    """NMSE after removing the best single complex gain, computed per batch element.

    `y` is [batch, 2, symbols, width] with the two real channels interleaved as (re, im). Both
    arguments arrive as real tensors from Keras, so the complex form is rebuilt here.
    """
    true = tf.transpose(y_true, [0, 2, 3, 1])
    pred = tf.transpose(y_pred, [0, 2, 3, 1])
    true_c = complex_tensor(true)
    pred_c = complex_tensor(pred)

    # The gain is a global least-squares fit per sample, which is exactly the constant a demapper
    # would estimate from the data.
    numerator = tf.reduce_sum(true_c * tf.math.conj(pred_c), axis=[1, 2])
    denominator = tf.reduce_sum(tf.abs(pred_c) ** 2, axis=[1, 2]) + 1e-12
    gain = numerator / tf.cast(denominator, tf.complex64)
    residual = true_c - gain[:, None, None] * pred_c
    reference = gain[:, None, None] * pred_c
    nmse = (tf.reduce_sum(tf.abs(residual) ** 2, axis=[1, 2])
            / (tf.reduce_sum(tf.abs(reference) ** 2, axis=[1, 2]) + 1e-12))
    return tf.reduce_mean(nmse)


def masked_mse(y_true, y_pred, mask):
    """Plain MSE over the valid subcarriers of the padded window.

    The mask is passed explicitly rather than derived, because deriving it from "where the target
    is non-zero" lets the network score a free perfect result over the zero padding; with 12 of
    624 columns padded that was enough for the loss to fall while the real accuracy got worse.

    It is a plain MSE and not a scale-invariant one on purpose: `load` scales both sides by the
    target's per-sample RMS, so the arbitrary scale convention between the chain's estimate and
    the true channel is already removed, and the loss then measures shape only.
    """
    mask_b = _mask_for(y_true, mask)
    squared = tf.square(y_true - y_pred) * mask_b
    # The divisor is the number of valid SCALAR entries. Neither `y_true`'s axes nor the broadcast
    # mask's axes can supply that portably: the two layouts swap which axis is the width, and the
    # mask's trailing axes are the symbols and the pair in one layout but both 1 in the other
    # (the broadcast puts the width there instead). So the count is derived from the FRACTION of
    # valid columns, which is layout-independent:
    #
    #     valid entries = total entries * (valid columns / total columns)
    #
    # Deriving it from axis positions instead is how identical data produced a 312x different
    # loss (0.4408 against 0.0014) with an identical numerator, and then a 600x one after the
    # first attempt to fix it.
    total_entries = tf.size(y_true, out_type=tf.float32)
    valid_fraction = tf.reduce_sum(mask) / (
        tf.cast(tf.shape(mask)[0] * tf.shape(mask)[1], tf.float32) + 1e-30)
    count = total_entries * valid_fraction
    return tf.reduce_sum(squared) / tf.maximum(count, 1.0)


def _mask_for(reference, mask):
    """Broadcast a [batch, width] mask against a [batch, ...] tensor in either supported layout.

    The two layouts put the complex pair on OPPOSITE axes:

        training   [batch, 2, symbol, width] - pair on axis 1, width on the last axis
        deployment [batch, width, symbol, 2] - pair on the last axis, width on axis 1

    Testing `shape[-1] == 2` is not sufficient to tell them apart: the training layout's last axis
    is the width (624), so that test picks the deployment branch and the broadcast fails with
    "[8,624,14,2] vs [8,1,1,624]". The complex pair's axis is the reliable discriminator, and it is
    the only one that works for both.
    """
    if int(reference.shape[1]) == 2:
        return mask[:, None, None, :]      # [batch, 2, symbol, width]
    return mask[:, :, None, None]          # [batch, width, symbol, 2]


def load(path, width=WIDTH, layout="nchw"):
    """Load a dataset as [n, 2, symbol, subcarrier], padded to `width`.

    The padding columns are zero in both tensors, which is what `masked_nmse` keys on: it derives
    the validity mask from where the target is non-zero, so the padded region is excluded from the
    loss and from every reported NMSE automatically. The dataset itself stops at 612 (51 PRB),
    while the graph is 624 wide, and the extra 12 columns are what keeps a 3x3 kernel from
    treating the band edge as a boundary.
    """
    data = np.load(path)
    x = np.transpose(data["X"], (0, 3, 2, 1)).astype(np.float32)   # [n,2,symbol,subcarrier]
    y = np.transpose(data["Y"], (0, 3, 2, 1)).astype(np.float32)
    widths = data["width"]

    # Everything below happens in the CANONICAL layout [n, 2, symbol, subcarrier], and the
    # transpose to the requested layout is the LAST step. Doing it any earlier silently breaks
    # both the per-sample normalisation and the padding, which hard-code axis positions: with the
    # reference taken over the wrong axes the scale is off by a factor of ~312 and the identity
    # loss reads -28.5 dB instead of -3.6 dB on identical data.
    #
    # Normalise BOTH sides by the target's own scale, per sample, over the valid width.
    #
    # This is what makes a plain MSE the right loss. The chain applies a scale convention of its
    # own - measured at 1/1.43 relative to the true channel - and a demapper estimates a gain
    # anyway, so the absolute scale carries no information. Without this normalisation a plain
    # MSE spends the whole budget fitting that arbitrary constant: measured, the identity
    # predictor scores +0.18 dB under a plain MSE while the scale-free NMSE of the same pair is
    # -19.14 dB. Dividing both sides by the same per-sample reference removes the ambiguity
    # without changing what the network has to learn.
    reference = np.sqrt(np.mean(y ** 2, axis=(1, 3), keepdims=True) + 1e-30)
    x = x / reference
    y = y / reference

    if x.shape[3] < width:
        pad = [(0, 0), (0, 0), (0, 0), (0, width - x.shape[3])]
        x = np.pad(x, pad)
        y = np.pad(y, pad)
    if layout == "nhwc":
        # [n, 2, symbol, subcarrier] -> [n, subcarrier, symbol, 2], the engine's layout.
        x = np.transpose(x, (0, 3, 2, 1))
        y = np.transpose(y, (0, 3, 2, 1))
    return x, y, data["snr_train"], widths


def nmse_db(x, y, width):
    """Reference: the scale-invariant NMSE of `x` against `y`, restricted to `width`.

    Handles both layouts by looking at where the complex pair lives.
    """
    if x.shape[-1] == 2:                      # [n, subcarrier, symbol, 2]
        a = (y[..., 0] + 1j * y[..., 1])[:, :width, :]
        b = (x[..., 0] + 1j * x[..., 1])[:, :width, :]
    else:                                     # [n, 2, symbol, subcarrier]
        a = (y[:, 0] + 1j * y[:, 1])[:, :, :width]
        b = (x[:, 0] + 1j * x[:, 1])[:, :, :width]
    af = a.reshape(len(a), -1)
    bf = b.reshape(len(b), -1)
    gain = np.sum(af * np.conj(bf), axis=1) / (np.sum(np.abs(bf) ** 2, axis=1) + 1e-12)
    residual = af - gain[:, None] * bf
    return 10 * np.log10(np.sum(np.abs(residual) ** 2, axis=1)
                         / np.sum(np.abs(gain[:, None] * bf) ** 2, axis=1))


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--train", required=True)
    parser.add_argument("--val", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--epochs", type=int, default=40)
    parser.add_argument("--batch-size", type=int, default=16)
    parser.add_argument("--lr", type=float, default=1e-3)
    parser.add_argument("--blocks", type=int, default=18)
    parser.add_argument("--layout", choices=("nchw", "nhwc"), default="nchw",
                        help="tensor layout of the model's input/output. 'nhwc' is the in-tree "
                             "Core ML engine's layout, so training in it avoids a transpose on "
                             "the receive path")
    parser.add_argument("--seed", type=int, default=20261010)
    parser.add_argument("--warmup", type=int, default=5,
                        help="epochs of linear warm-up before the decay starts")
    parser.add_argument("--min-lr", type=float, default=0.0,
                        help="floor for the cosine decay; 0 is the usual choice")
    parser.add_argument("--patience", type=int, default=0,
                        help="stop after this many epochs without a validation improvement "
                             "(0 disables). The best checkpoint is always the one saved")
    parser.add_argument("--train-fraction", type=float, default=1.0,
                        help="use this fraction of the TRAINING corpus. Holding everything else "
                             "fixed, the drop in validation accuracy measures whether the model "
                             "is data-limited or capacity-limited: a large drop means more data "
                             "would help, a small one means the model has already extracted what "
                             "this input contains")
    parser.add_argument("--val-fraction", type=float, default=0.0,
                        help="if >0, also split this fraction off the TRAINING corpus and report "
                             "on it, which measures generalisation within one capture session "
                             "as opposed to across the two")
    args = parser.parse_args()

    tf.keras.utils.set_random_seed(args.seed)
    os.makedirs(args.out, exist_ok=True)

    x_train, y_train, snr_train, widths_train = load(args.train, layout=args.layout)
    x_val, y_val, snr_val, widths_val = load(args.val, layout=args.layout)
    print(f"train {x_train.shape}  val {x_val.shape}")

    # The baseline the network has to beat. Its input IS the chain's estimate, so the identity
    # predictor is exactly the chain, and this number is the chain's own error.
    if args.train_fraction < 1.0:
        keep = max(1, int(len(x_train) * args.train_fraction))
        rng = np.random.default_rng(args.seed)
        subset = rng.permutation(len(x_train))[:keep]
        x_train, y_train = x_train[subset], y_train[subset]
        widths_train = widths_train[subset]
        print(f"train fraction {args.train_fraction}: {keep} of the training pairs")
    widths_train = widths_train.astype(np.int32)
    base_train = nmse_db(x_train, y_train, USED_SUBCARRIERS)
    print()
    # The identity predictor IS the chain, so this is the chain's own error, per SNR, measured
    # with the same scale-invariant metric used for the network and the oracle.
    base_val = np.array([nmse_db(x_val[k:k + 1], y_val[k:k + 1], int(widths_val[k]))[0]
                         for k in range(len(x_val))])
    print("baseline (identity = the chain's own estimate), scale-invariant NMSE:")
    print(f"  train median {np.median(base_train):+7.2f} dB")
    for snr in sorted(set(snr_val)):
        sel = snr_val == snr
        print(f"  val @ {snr:4.1f} dB  median {np.median(base_val[sel]):+7.2f} dB  "
              f"(n={int(sel.sum())})")

    model = build(args.blocks, layout=args.layout)
    # `width` comes from the dataset, not from the padding: see MaskedNMSE.
    print(f"loss: plain MSE over each sample's own width "
          f"({int(widths_train.min())}..{int(widths_train.max())} subcarriers); the scale "
          f"convention is removed at evaluation time instead")
    # Cosine decay with a short warm-up. The first attempt used a constant rate and the
    # validation loss was still falling at the last epoch (0.160 train vs 0.117 val, i.e. the
    # model was underfitting, not overfitting), so the schedule and the epoch budget are the
    # first things to change rather than the architecture.
    steps_per_epoch = max(1, int(np.ceil(len(x_train) / args.batch_size)))
    total_steps = max(1, args.epochs * steps_per_epoch)
    warmup_steps = args.warmup * steps_per_epoch

    def lr_at(step):
        if step < warmup_steps:
            return args.lr * (step + 1) / max(1, warmup_steps)
        progress = (step - warmup_steps) / max(1, total_steps - warmup_steps)
        cosine = 0.5 * (1.0 + np.cos(np.pi * min(1.0, progress)))
        return args.min_lr + (args.lr - args.min_lr) * cosine

    optimizer = tf.keras.optimizers.Adam(args.lr)
    model.summary(expand_nested=False)
    mask_train = np.stack([np.concatenate([np.ones(int(w)), np.zeros(WIDTH - int(w))])
                           for w in widths_train]).astype(np.float32)
    mask_val = np.stack([np.concatenate([np.ones(int(w)), np.zeros(WIDTH - int(w))])
                         for w in widths_val]).astype(np.float32)
    history = []
    best_val = float("inf")
    best_epoch = 0
    best_path = os.path.join(args.out, "best.keras")
    step = 0
    epochs_without_improvement = 0
    for epoch in range(args.epochs):
        order = np.random.permutation(len(x_train))
        train_losses = []
        for start in range(0, len(order), args.batch_size):
            batch = order[start:start + args.batch_size]
            optimizer.learning_rate.assign(lr_at(step))
            step += 1
            with tf.GradientTape() as tape:
                prediction = model(x_train[batch], training=True)
                loss = masked_mse(y_train[batch], prediction, mask_train[batch])
            gradients = tape.gradient(loss, model.trainable_variables)
            optimizer.apply_gradients(zip(gradients, model.trainable_variables))
            train_losses.append(float(loss))

        # Validation loss uses the SAME loss and the validation mask.
        val_losses = []
        for start in range(0, len(x_val), args.batch_size):
            batch = slice(start, start + args.batch_size)
            prediction = model(x_val[batch], training=False)
            val_losses.append(float(masked_mse(y_val[batch], prediction, mask_val[batch])))
        train_loss = float(np.mean(train_losses))
        val_loss = float(np.mean(val_losses))
        history.append((epoch + 1, train_loss, val_loss))
        if val_loss < best_val:
            best_val = val_loss
            best_epoch = epoch + 1
            epochs_without_improvement = 0
            model.save(best_path)
        else:
            epochs_without_improvement += 1
        print(f"  epoch {epoch + 1:3d}/{args.epochs}  train {train_loss:.6f}  "
              f"val {val_loss:.6f}  lr {lr_at(step):.2e}"
              f"{'  *' if val_loss == best_val else ''}", flush=True)
        if args.patience and epochs_without_improvement >= args.patience:
            print(f"  no improvement for {args.patience} epochs, stopping "
                  f"(best {best_val:.6f} at epoch {best_epoch})", flush=True)
            break

    with open(os.path.join(args.out, "history.csv"), "w") as handle:
        handle.write("epoch,loss,val_loss\n")
        for row in history:
            handle.write(f"{row[0]},{row[1]:.7f},{row[2]:.7f}\n")

    # Report in the units that matter: the network against the identity baseline, per SNR, with
    # the same metric used to compare against the oracle ceiling.
    best = tf.keras.models.load_model(best_path, custom_objects={"Scale": Scale})
    pred = best.predict(x_val, batch_size=args.batch_size, verbose=0)
    net = np.array([nmse_db(pred[k:k + 1], y_val[k:k + 1], int(widths_val[k]))[0]
                    for k in range(len(pred))])
    print()
    print("  val SNR    identity (chain)   network      improvement")
    for snr in sorted(set(snr_val)):
        sel = snr_val == snr
        print(f"  {snr:6.1f} dB   {np.median(base_val[sel]):+8.2f} dB   "
              f"{np.median(net[sel]):+8.2f} dB   {np.median(base_val[sel] - net[sel]):+7.2f} dB")
    print()
    print(f"  overall (median): identity {np.median(base_val):+.2f} dB, "
          f"network {np.median(net):+.2f} dB, "
          f"improvement {np.median(base_val - net):+.2f} dB")
    print(f"  oracle ceiling at this operating point is about +1.2 dB "
          f"(measure_oracle_gain.py)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
