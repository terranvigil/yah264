# Shot-based encoding

Shot-based encoding gives each shot of a title its own settings. yah264 does
the part that belongs inside an encoder. It finds the shots, puts a keyframe on
every cut, sizes each shot's CRF against the whole title in one pass, and
exposes the hooks an outside search needs. The search itself belongs to an
orchestrator that runs above the encoder and handles the trial encodes, the
resolution ladder and the quality metric. The contract between the two is the
[engine interface](engine-interface.md), which this page doesn't repeat.

Quality figures on this page are on VMAF v1, except the per-shot oracle in
What didn't work, which is on VMAF-NEG (earlier metric).

## How it works

**The pre-scan.** The shot detector is the lookahead's own scene-cut decision
run ahead of the encode. Because it replays the same state machine, flash guard
included, the keyframes it reports are the ones the encode places. The one
exception can be a scroll the search loses two or more frames in a row, because
the scan traces the picture's motion back only a few frames. The scan runs in
parallel and codes nothing. From a file it's a pass of its own
that reads each frame's luma, keeps a byte per frame and drops the picture. The
encode then rewinds and streams as usual, so memory stays at what a plain
encode uses. Because a pipe can't be read twice, the shot modes hold piped
input in memory up to the limit and refuse past it. Plain encodes stream from a
pipe without that cost. [The options reference](options.md) has the memory
figures.

**The shot table.** For each shot the scan gives the first and last frame, the
mean and peak lowres intra cost, the mean inter cost and the ratio of the two.
`--shot-table` prints it as JSON on stderr. `--scan-out FILE` saves the scan
and `--scan-in FILE` reuses it. The scan depends on the frames, the CRF or QP
and a few scan settings, so each CRF of a ladder needs its own. A saved scan is refused unless the frame count, geometry, scan
settings and a hash of three frames' luma all match.

**`--cut-split`.** The threaded encoder already codes each GOP on its own
encoder instance. `--cut-split` moves those GOP boundaries onto the cuts. Each
shot becomes its own unit and each cut a clean seek point. A shot longer than
the keyframe interval still splits at the interval. The option is opt-in
because it changes the stream. It costs no compression, since predicting
across a cut gains nothing.

**`--shot-crf`.** Turns on `--cut-split` and gives each shot its own CRF from
the shot table:

    crf_shot = crf + 6 * (1 - qcomp) * log2(C_shot / C_title)

C is the shot's mean lowres inter cost. `C_title` is the frame-weighted mean
over the title. The formula uses qcomp 0.6 and clamps the offset at 4 QP
either way. Shots under 24 frames take their predecessor's offset. A shot
spanning several GOPs gives them all the same CRF. `--shot-crf` applies under
CRF only. Within a shot, mb-tree and AQ work as usual. `--shot-crf` adds the
across-shot term that a flat CRF can't. Because the plan depends only on the
input and the parameters, the output at one thread is byte-identical run to
run. Nothing is encoded twice and no trial encode runs.

**The hooks.** These are the options an outside search drives:

- `--plan` sets zones: forced IDRs and per-range QP offsets.
- `--qpfile` gives a per-frame type and absolute QP.
- `--frame-stats` writes one JSON line per coded frame.
- `--segment-out` writes one file per GOP. Each file has its own parameter
  sets.
- `--gop-threads` fixes each GOP's frame-thread count.

With the same parameters and the same `--gop-threads` setting, a shot encoded
alone reproduces its bytes in the full encode. That's guaranteed at one thread.
With more threads it's best effort, in line with the repeatability rule for
threaded output. `scripts/shot_determinism.sh` checks it. With `T=1` it fails
on a mismatch, while the threaded default only warns.

## What an orchestrator does with them

The orchestrator is a separate Go project. It's codec-agnostic and meant to
drive yah264, yah265 and yaav1 through the same contract. A prototype has run
against yah264's hooks, though the full tool isn't built yet. Its pipeline is
five stages in a row. Each stage is a command that takes files in and writes
files out:

```
analyze  ->  probe  ->  score  ->  hull+select  ->  assemble (+package)
```

1. **analyze.** Ask the engine for the shot table
   (`--cut-split --shot-table --scan-out`) and write `shots.json`. It runs no
   scene detection of its own, because the boundaries have to be the ones the
   engine cuts on or the segments won't line up. A user plan can add forced
   boundaries such as chapter marks.
2. **probe.** Each grid cell is one full-title encode at a resolution and a
   CRF. It runs with `--scan-in`, a `--plan` that puts an IDR on every shot
   start, a fixed `--gop-threads`, `--segment-out` and `--frame-stats`.
   Whole-title encodes give the same bytes as per-shot jobs. They win because
   the engine schedules shots across its GOP workers better than an outside
   queue would.
3. **score.** Decode each segment, scale segment and source to display
   resolution (bicubic) and score VMAF v1 per frame. Bits come from the segment file.
4. **hull and select.** For each unit keep the upper convex hull of
   (bits, frames x quality). For a slope lambda each unit takes the point that
   maximizes `frames * quality - lambda * bits`. Sweeping lambda traces the
   title's curve. The rungs are read off that curve.
5. **assemble.** Join the chosen segments in order. Because each segment has
   its own parameter sets, the result is a valid stream.

The orchestrator owns the scaler, the metric, the hull, the selection, the
assembly, packaging and all trial encodes. It never asks the engine to switch
resolution mid-encode, to score quality, or to change a default.

The prototype set two rules. The unit of allocation is the engine's GOP, not
the shot, since a shot longer than the keyframe interval becomes several GOPs.
Read the unit map back from `--frame-stats`, or set the keyframe interval at
or above the longest shot. Each unit's objective is also weighted by its
frame count.

## What we chose and why

| choice | why |
|---|---|
| the encoder owns the QP axis; resolution and the ladder live above it | The lookahead already computes the costs. A ladder needs a scaler, a decode and a metric. An encoder that scored itself with the metric it's judged on would be grading its own homework. |
| `--shot-crf` and `--cut-split` opt-in | Both move GOP boundaries and change the stream. |
| shot CRF from the qcomp form at shot level, clamped at 4 QP | It takes one pass with no trial encodes. Against plain CRF on ten 1080p real titles it reads -3.6% median BD-VMAF v1 and -5.1% median BD-PSNR-Y (mean of per-frame values). |
| no demuxer in the library or CLI | Real inputs are compressed mezzanines, so "mp4 support" means taking on libavformat and libavcodec. Pipe from ffmpeg instead. |
| shot modes read a file twice instead of buffering it | Memory stays at a plain encode's. A whole-input buffer was 38 GB for ten minutes of 1080p. |
| gates against our own flat CRF, plus a per-shot floor | Equal CRF isn't equal quality across encoders. A mode that wins the average by starving one shot is a visible regression. |
| the plan, forces and stats share one input-frame index from zero | The orchestrator never translates between coding order and display order. |

Measured against plain CRF at the same setting over five CRF points,
`--shot-crf` reads:

| content | BD-rate, VMAF | BD-rate, PSNR-Y |
|---|---:|---:|
| ten real titles at 1080p: three short segments (two of 2 minutes, Meridian's of 90 s) and seven 10-minute excerpts | -3.6% median on v1, 9 of 10 better | -5.1% median, 9 of 10 better |
| the three short segments | -7.4% median on v1, 2 of 3 better | -5.7% median, 3 of 3 better |
| the seven 10-minute excerpts | -3.5% median on v1, 7 of 7 better | -4.4% median, 6 of 7 better |
| three five-shot sequences at CIF, 720p and 1080p | -7.7% to -11.8% on v1 | |

The ten titles ran CRF 21 to 33 at three threads. The five-shot sequences ran
CRF 22 to 34 at CIF and 720p and 26 to 38 at 1080p, at two threads. PSNR-Y in
the table is the mean of the per-frame values. Pooled as one mean squared
error over the whole clip, it reads the other way, with only one title better. That pooling is ruled by the
hardest frames. Those are where the per-shot offsets let quality drop.
Chimera, a montage of very unlike shots, is the one title that loses on v1.

The prototype's measured hull at one resolution, over five CRF points with two
threads per GOP, reads:

| window | against flat CRF | against `--shot-crf` |
|---|---:|---:|
| the five-shot 720p sequence | -9.1% | -3.6% |
| a 3000-frame Big Buck Bunny window with 17 shots in 22 GOPs | -1.6% | -2.6% |

On the Big Buck Bunny window the hull misses its 3% bar over `--shot-crf`.

Joining one cell's segments reproduced that cell's encode byte for byte.

## What didn't work

| idea | why not |
|---|---|
| per-shot tool selection (classify shots as grainy, flat, high-motion or static and switch psy-trellis, mb-tree, decimation or AQ strength per class) | A per-shot oracle on long-form windows put a perfect selector at about 1%. That doesn't pay for the machinery. Psy-trellis stays a manual `--tune grain`. |
| per-shot resolution inside one H.264 stream | Because AVC has no reference-picture resampling, a switch needs new parameter sets, a keyframe and a player that copes. Segmented delivery makes it moot. |
| an unweighted per-unit objective in the hull selection | Units of unequal length get the wrong points. The Big Buck Bunny assembly came out 4.4% worse than flat CRF. |

## Open questions

- On VMAF v1, `--shot-crf` clears its 1% kill line for real content. PSNR-Y
  agrees when it's averaged over frames and disagrees when it's pooled over
  the whole clip. Which reading a service cares about decides whether the hard
  shots can give up that much.
- On the Big Buck Bunny window above, `--shot-crf` reads 1.1% worse than flat
  CRF on the same GOPs. That points at the pre-scan's inter cost misreading
  animated pans. The loss looks local to that window: every animated title in
  the ten-title set still wins, Big Buck Bunny's 10-minute excerpt included.
- Because CRF works in whole QP steps, shot offsets move bitrate in jumps of
  about 12%. Fractional QP is a separate item.
- The measured hull with a resolution ladder hasn't run. It would use sparse
  grids of about three resolutions by four QPs at a fast preset. Its bar is to
  come within 1% BD of the exhaustive hull at half the encodes. A predicted
  hull from the shot table's features starts only if that stage shows trial
  encodes are the cost that matters.
- The prototype ran on two windows and cleared the 3% bar over `--shot-crf` on
  one. The rest of the long-form corpus and the other two multi-shot sequences
  are still to run.

## Measuring it

- Each stage gate is BD-rate on VMAF v1 against our own flat CRF, from
  `scripts/bdcompare.py --vmaf --no-cache` over five-point CRF sweeps.
- Because the ten-clip board is single-shot clips, a shot-based gain on it is
  zero by construction. `scripts/make_multishot.py` builds the five-shot
  sequences. `scripts/multishot_bd.py` scores them with the per-shot floor.
  The real test is the [long-form corpus](corpus-sources.md).
- `T=1 scripts/shot_determinism.sh` is the determinism gate. Without `T=1` it
  only reports.
