<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/yah264-logo-dark-v2.png">
  <img alt="yah264" src="assets/yah264-logo-light-v2.png" width="454">
</picture>

[Docs](#documentation) · [What](#what) · [Plan](#plan) · [Status](#status) · [Details](#details) · [Verify](#verify) · [Hardware](#hardware-option) · [Shot-aware](#shot-aware-support) · [Up next](#up-next) · [Build](#build) · [Contributing](#contributing) · [License](#license)

## What

A super-fast, highly efficient H.264/AVC FLOSS encoder.

## YAH264?

A fast open-source H.264 encoder exists. For 20 years x264 has led software encoding on speed and quality, with its hottest code (motion search, deblocking, CABAC) in tens of thousands of lines of hand-written assembly.

I used to start a codec feature by pulling up the specs and spending weeks for small gains. Coding agents now let you iterate over many algorithmic optimizations at once: prompt with a long list of ideas and in minutes or hours you have an answer.

One fun example was the skip check for prediction reuse. After trying a number of options, the Cauchy-Schwarz inequality won clearly. It bounds every transform coefficient by the energy of the residual with its mean removed. If every bound is under the quantizer's threshold, the block must be zero and we skip the transform. On our "sunflower" test clip, 79% of the skip check's transforms disappeared.

## Plan

We use coding agents to explore the design space. Each coding tool is a slot with several candidate algorithms, which we generate, implement and benchmark against an objective metric until the best combination wins:

1. Build a standard H.264 encoder with x264's feature set and options.
2. Capture x264's speed and quality baseline on a fixed test set.
3. Measure the speed and compression gaps.
4. Try techniques on each coding tool to see how much of the gap closes.
5. Stop when iterations stop paying.
6. Go through three stages: single-threaded C, multi-threaded, then multi-threaded with SIMD.

## Status

yah264 has passed x264 on speed, compression and quality. The test set runs from CIF to 4K at three lengths: short test clips, 2-minute segments of real titles and 10-minute excerpts of open-licensed films. In every group yah264 is faster at the same file size, with the same or better quality. Figures are wall-time speedups over x264.

| goal | what runs on each side | how much faster than x264 (median, across the groups) | slowest cell |
|---|---|--:|--:|
| 1 | plain C, one thread | 1.37x to 2.17x | 1.35x |
| 2 | plain C, all cores | 1.37x to 2.08x | 1.33x |
| 3 | fastest build (yah264 NEON vs x264's assembly), all cores | 1.28x to 1.92x | 1.12x |

NOTE: Most of the work was on arm64, because an Apple M5 is my development machine. After parity I optimized for other platforms and instruction sets too.

## Details

On 52 rate ladders over real titles, yah264 uses a median 10% fewer bits than x264 for the same VMAF v1 score. See the [results page](https://terranvigil.github.io/yah264/results.html) for every cell.

The table shows how many times faster yah264 is than x264 on three rented 32-vCPU cloud machines. Files are the same size, and x264 picks its own thread count. Each figure is the median over three 1080p clips. The 16-vCPU rows fix the encoder's vCPUs with `taskset`.

| goal | AMD EPYC 9R14 (AVX-512) | Intel Xeon 8488C (AVX-512) | AWS Graviton4 (NEON) |
|---|--:|--:|--:|
| 3: as shipped, SIMD on 16 vCPUs | 1.27x | 1.18x | 1.68x |
| 1: plain C on one thread | 1.50x | 1.45x | 1.60x |
| 2: plain C on 16 vCPUs | 1.58x | 1.49x | 1.90x |
| as shipped, whole machine, auto threads | 1.17x | 1.24x | 1.75x |

yah264 wins on every clip from 1 vCPU to the whole machine on all three, and with only AVX2 or SSE4.2 on x86 too. At 2 to 8 vCPUs its median lead over four clips is about 1.4x on the EPYC, 1.3x on the Xeon and 1.75x on Graviton4. The ratio to x264 is better on Graviton4 for two reasons. x264's x86 build has hand-written assembly for parts that run as C on arm64. And Graviton4 runs yah264 at more instructions per cycle than the x86 chips do.

We also compare yah264's own time across machines. With AVX-512, the EPYC about ties Graviton4 at 1 to 4 vCPUs. The Xeon has two vCPUs per core, so we compare it core for core. It's faster at 1 to 4 cores and about level at 8. x86 doesn't match Graviton4 yet in three places:

- At 8 and 16 vCPUs, yah264 on the EPYC takes 7% and 20% longer than on Graviton4 on clips of 10 to 20 seconds. On two clips of about two minutes it takes 3% and 8% longer.
- On the whole machine, the EPYC takes 1.30 times as long as Graviton4. The Xeon takes 1.55 times as long, with 16 cores against 32.
- With only SSE4.2, the EPYC is behind at low vCPU counts too. It takes 5% to 12% longer at 1 to 4 vCPUs.

The plan is to cut the time threads wait at 8 and 16 vCPUs and to keep cross-cache reads local. The [threading notes](docs/threading.md) cover the causes.

## Verify

`make review` runs a smaller HD board, as [check it yourself](https://terranvigil.github.io/yah264/check-it-yourself.html) explains.

## Hardware option?

On Macs, `--hw videotoolbox` uses Apple's hardware encoder instead of our SIMD build. Medians over the [hardware table](https://terranvigil.github.io/yah264/results.html#the-hardware-mode)'s ten clips at the same bitrate:

| mode | wall time | CPU used | VMAF |
|---|--:|--:|--:|
| `--hw videotoolbox` vs yah264 SIMD | 1.17x as long | 1/15 as much | 7 points lower (VMAF v1) |

## Shot-aware support

yah264 adapts per shot in a single pass and exposes what an external tool needs for a full per-shot search. Both options are off by default. Neither re-encodes. One scan of the source file (no pipes) runs before encoding.

`--cut-split` starts every shot on its own keyframe, on top of the regular interval. A shot can then be seeked to, packaged or replaced alone. Because predicting across a cut gains nothing, it costs no compression. The default scene-cut detection only makes a sudden change an intra frame inside the lookahead.

`--shot-crf` raises CRF on hard shots and lowers it on easy ones. On ten real titles at 1080p it needs a median 3.6% fewer bits for the same VMAF v1 score and wins on nine. PSNR-Y averaged over frames agrees. Pooled over the clip it reads the other way, because the hardest shots are where quality drops.

A full search encodes each shot several ways in parallel, keeps the best and joins them. A shot encoded alone matches the full encode exactly (guaranteed at one thread, usual with more), so trials are exact previews and any shot can be redone later. See [the engine interface](docs/engine-interface.md).

## Up next

Next are the EPYC rows that still trail Graviton4: 8 and 16 vCPUs and the whole machine ([threading notes](docs/threading.md)). Then come the convex-hull stages in [the plan](docs/plan.md) and [shot-based encoding](docs/shot-based.md).

## Documentation

- [How video encoding works](https://terranvigil.github.io/yah264/encoding.html): concepts every codec shares
- [How H.264 works](https://terranvigil.github.io/yah264/how-h264-works.html): the standard's tools
- [Getting started](https://terranvigil.github.io/yah264/start.html): build, run, presets
- [Design](https://terranvigil.github.io/yah264/design.html): how the encoder fits together
- [Threading](https://terranvigil.github.io/yah264/threading.html): the many-core pipeline
- [Results](https://terranvigil.github.io/yah264/results.html): goal tables and quality maps
- [Check it yourself](https://terranvigil.github.io/yah264/check-it-yourself.html): reproduce the numbers

## Build

Requires a C11 compiler, Meson >= 1.1, and Ninja.

```sh
meson setup build && ninja -C build
meson test -C build
```

[Getting started](https://terranvigil.github.io/yah264/start.html) covers encoding, including inside ffmpeg with `-c:v libyah264`.

## Contributing

Issues and pull requests are welcome. [CONTRIBUTING.md](CONTRIBUTING.md) has the ground rules.

Every change must clear the recon-match gate: the encoder's copy of each
decoded frame, which it predicts from, must match an independent decoder's
output bit for bit. Output is free to change; the encoder's picture of its own
output is not. `make test` runs the unit tests and `make conformance` the gate.

## License

GPL-2.0-or-later, stated per file and in `LICENSE`. Linking yah264 into a
product puts the product under the GPL unless it holds the commercial license, the same
arrangement x264 and x265 use.
Commercial terms: terranvigil@gmail.com.
