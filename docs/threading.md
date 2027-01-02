# Threading

yah264 is parallel at two levels. Inside one instance the library runs a
macroblock-row wavefront that consecutive frames of a GOP overlap on. Across
instances the command-line tool runs GOP-parallel workers. Each worker is a
whole encoder coding its own closed GOP. The library decides how one instance
uses a thread budget, and the caller splits a budget across instances.

The site's [threading page](threading.html) draws the wavefront and the auto
rule.

## How it works

### How auto picks the thread count

`param.threads` is one instance's budget: 0 lets the library decide, 1 is
serial, and N means up to N. A set `frame_threads` fixes the wavefront width
and wins, because each of the CLI's GOP workers has its own share. The
resolved width is

```
min(request or auto, yah264_frame_thread_cap(width, height))
auto = min(online cores, affinity mask, cgroup CPU quota, 24)
```

Auto above 16 threads sizes the staircase lag for a 16-thread budget (see
[the lag](#frames-overlapping-inside-a-gop)), so it writes the same bytes as
16 threads. One-pass `--bitrate` and two-pass with a VBV
stay at 16 under auto, because the GOP-worker count moves their bits.

`y264_machine_threads()` in `src/common/cpu.c` counts the cores. On Apple
Silicon it sums every level in `hw.nperflevels` without assuming which is the
performance tier. Elsewhere it uses `sysconf(_SC_NPROCESSORS_ONLN)`. On
Linux the count is capped by the affinity mask and the cgroup CPU quota
(v1 or v2, the smallest limit up the hierarchy, rounded up), so auto under
`taskset` or in a container can resolve to fewer threads, and its output
then differs from an unlimited run. The ceiling of 24 applies to auto only.
An explicit request passes through, although the picture cap still clamps
it.

`yah264_frame_thread_cap` depends on the picture alone. For R macroblock rows
and C columns, with k frames overlapping `lag` rows apart:

```
one frame's diagonal retires in   2(R-1) + C                    macroblock-times
the group of k retires in         2(R-1) + C + (k-1)*2*lag
cap = k*R*C / group time, floored at Y264_MT_POOL_MIN (2)
```

A frame whose one-frame cap is under 16 is narrow and gets k=2: an anchor plus
one frame whose rows wait on the anchor's. Wider frames get k=1. The formula
is `frame_thread_cap_k` in `src/encoder/encoder.c`.

| resolution | cap | 4 | 8 | 12 | 16 | 32 | 64 cores |
|---|--:|--:|--:|--:|--:|--:|--:|
| QCIF 176x144 | 5 | 4 | 5 | 5 | 5 | 5 | 5 |
| CIF 352x288 | 12 | 4 | 8 | 12 | 12 | 12 | 12 |
| 720p | 21 | 4 | 8 | 12 | 16 | 21 | 21 |
| 1080p | 32 | 4 | 8 | 12 | 16 | 24 | 24 |
| 4K | 63 | 4 | 8 | 12 | 16 | 24 | 24 |

The exported `yah264_threads_auto()` lets a caller splitting work across
instances size its budget from the library's own number. Through ffmpeg,
`-threads N` passes straight through and leaving it out gets auto, which is
also the CLI's `--threads` default.

### The macroblock-row wavefront

Each macroblock needs its left, top, top-left and top-right neighbors
finished. Row r may code macroblock x once row r-1 has finished x+2, so the
work advances as a diagonal. The schedule depends only on frame geometry:
threads race to execute cells, never to decide what a cell reads.

Analysis and reconstruction run on the wavefront. One serial entropy pass per
frame trails the rows and holds everything in raster order: the CABAC engine
and its contexts, the CAVLC bitstream and skip run, and the `mb_qp_delta`
chain. It consumes committed per-macroblock records and never feeds
analysis. Two rules keep the split sound:

- **RD bit estimates use a row-private context.** CABAC RD and RDOQ can't read
  the live engine, whose state holds the whole frame's raster history. Each
  row starts from a snapshot published at macroblock (1, r-1) and advances it
  over its own committed decisions, WPP-style. The snapshot holds just the
  contexts a 4:2:0 macroblock can reach, about 460 bytes. At 4:4:4 it holds
  the full range.
- **`mb_qp_delta` is priced from the QP map's raster predecessor**
  (`predict_prev_qp`) at every thread count, including one. The true entropy
  chain depends on which predecessor coded a delta, which under mb-tree, AQ or
  CRF makes output depend on where rows split.

Lookahead, frame typing, scene cuts and mb-tree follow input order on lowres
data and hand the wavefront finished per-macroblock maps. They run
[ahead of the encode](#the-lookahead-and-mb-tree-ahead-of-the-encode). Rate control
updates once per frame in coding order. Nothing reads a peer's in-flight
size estimate.

We start a row only when the row above is several macroblocks ahead. The
start lead is the row's width in macroblocks divided by twice the pool's
threads, between 2 and 16. At 1080p that's 15 with 4 threads, 7 with 8 and 3
with 16. With the minimum of 2, a row would stall whenever the row above ran a
little slower. The leads of all the workers' rows add up to at most half the
picture width, unless the minimum applies.

In pictures wider than 2560, the rows of the lookahead and the mb-tree start 15
columns behind, or half the row where that's less. A column there is 8 or 16
macroblocks. An mb-tree row at 3840 has 15 columns, so its lead is 7. The same
lead applies where a whole frame is deblocked at once and to I frames with CAVLC.
All of that needs at most 16 threads and frames that can overlap: no VBV, and
B-pyramid.

A row can still catch up with the row above. Its worker waits up to 25
microseconds, then sleeps until that row moves on. Without a VBV, and while rows
of another frame are in flight, it waits about 2 microseconds, or 25 when nothing
else is ready. Then it leaves the row (`ntp_park_hint`) and takes other work: a
row of another frame, or an older row that can go on. It also does so while any
other row is left waiting, because a worker asleep below that row couldn't take it
up. Any worker takes the row up again once the row above is 8 macroblocks ahead,
or a start lead if that's longer.
The row's private state moves with it, so the pool has a state for each started
row, up to two per worker.

When the workers lose much of their CPU time to other threads, they claim rows
in pairs, and a stalled row keeps its worker. The worker that claims row r also
runs row r+1, one macroblock behind. Half of the handoffs between rows then stay
on one thread. A worker takes row r alone when row r+1 is still held back by a
reference frame.

The pool decides this for each frame. Workers time every claim that covers a
fourth row: a quarter of the rows when they're claimed singly, about half when
they're paired. They add up how long they were ready to run but had no CPU. When
that passes 10% of the row time, the next frame's rows are paired.

The other threads don't have to belong to another process. The encoder runs a
few threads beside the pool, and on few CPUs those count too. In our veryfast
runs an encode alone on 2 CPUs had a median of 9% to 11%, so about half of its
readings were over the limit. Alone on 4 CPUs the median was 7%, and on 8 it
stayed under 10% nearly all the time. Two 8-thread encodes on the same 8 CPUs
were usually over it. None of this changes the output. It only decides which
worker runs a row.

The pool is `ntp_` in `src/common/threadpool.c`. It sees geometry, counters and
opaque tasks, never codec state. It has no progress getters, because a task
that could read how far a racing row has got would depend on scheduling. A
pool exists only above a resolved width of 1, so `--threads 1` is the serial
path.

The workers take a job of short tasks, such as copying an input into its padded
planes, only when they finish a row. With few threads at 1080p that can take
milliseconds, longer than the whole job. So the thread that submits such a job
runs some of its tasks too (`ntp_help_hint`). The lookahead's downscaling and
row analysis work the same way.

### The lookahead and mb-tree ahead of the encode

The encoder's own thread launches each burst. Whatever it computes between two
launches delays the next one, and the pool can run dry while it does. So above
one thread, two more threads do the lookahead's work and mb-tree's before that
thread needs the results.

The lookahead thread types frames `bframes + 1` ahead of the encode, or by less
with a short window (`--sync-lookahead`). That lead is long enough for the next
anchor. When an anchor is popped, every frame in the next anchor's window has
been pushed already. The mb-tree thread computes the next anchor's offsets
then, while the current burst is coded. It reads the same pixels and costs that
the anchor would have read later, so the offsets are the same. The next anchor
takes the result after checking that it was computed from its own inputs.

An anchor computes its mb-tree itself at the start of the stream, at an IDR and
where the stream ends inside its window. All of them do with `--open-gop`, with
a lead of `bframes` or less, or with a window (`--rc-lookahead`) of less than
`bframes + 3` frames.

The mb-tree thread reads the next burst's B frames from the lookahead ring after
the encoder has popped them. Without a VBV the ring keeps `bframes + 1` spare
slots, so new inputs don't reuse those frames until the next anchor, which waits
for the walk anyway.

### Cache domains

Some x86 chips split their cores into groups that each have their own L3,
such as the core dies of an EPYC. Row r reads the cells row r-1 has just
written, so when the two rows run in different groups those cells move
between caches. On an EPYC 9R14 with 8 cores per L3, 8 threads split over two
groups used about as much CPU time as 16 threads.

When the creating thread's CPU mask spans two or more L3 domains, the pool does three
things:

- It binds each worker to the CPUs of one domain. Workers go to domains in
  proportion to each domain's share of the mask.
- It prefers to give a worker a row whose row above ran in the same domain,
  both when a worker picks its next row and when a new row wakes an idle
  worker. This is a preference only: no worker sleeps while a row is
  ready, whatever its domain.
- The lookahead's and MB-tree's pool jobs prefer one home domain, the last
  worker's, and the lookahead and MB-tree threads are bound to it, even
  without the bind bit, so the lowres planes stay in one L3. A worker
  outside the home takes such a job only when nothing else is ready.

`y264_l3_domains()` in `src/common/cpu.c` reads the domains from sysfs and
keeps only the CPUs in the affinity mask. A container limited to part of a
domain uses that part. It does nothing with one domain, on systems without
sysfs, or when a domain holds only one CPU of the mask (binding would pin a
worker to that CPU).

A pool narrower than the mask, such as an 8-thread encode on a large machine or
a container held back only by a CPU quota, binds only when it opens as the only
live pool in the process and needs at most half of the mask's CPUs. It takes the
whole domains that cover its width, starting at the domain of the CPU the
creating thread runs on. It lets go for good, and the kernel spreads it, in two
cases:

- **A second pool opens in the process.** Two GOP encoders side by side do that.
  The 8-bit and 10-bit builds each count only their own pools, so one encoder
  of each doesn't.
- **Its CPUs are contended.** The pool can't see which domains other processes
  picked, so each worker reads from `/proc/thread-self/schedstat` how long it
  waited for a CPU, about every 20 ms. The pool lets go when the workers of a
  domain spend over 30% of their runnable time waiting, twice in a row. On the
  EPYC, 8-thread encodes alone stayed at 14% or less by that measure. Encodes
  that shared a domain reached 36% to 52%. It works across processes and
  containers. A quota that throttles the encode counts as waiting too.

A thread whose CPU mask something else has changed since keeps that mask. Where
the kernel doesn't report the wait, a narrow pool doesn't stay bound. Output
doesn't change, because the domain only decides which worker runs a row.

### Frames overlapping inside a GOP

The reference staircase is always on. It lets a frame start before its
reference finishes, with its rows held at least 4 macroblock rows behind
(`Y264_STAIR_LAG`). When a worker finishes a row of a P frame, or of a
reference B in a run of 2 or more B frames, it also deblocks
the rows that are now ready for it, extends their borders, builds their
half-pel planes and publishes them. Only one worker does this at a time, in row
order. If another worker is already doing it, that worker picks up the new row
as well. Publishing a row wakes one idle worker, and only if a row is ready to
start. That worker wakes the next one if more rows are ready. Vertical motion
vectors into that reference are clamped
to published rows, +40 pixels at the floor lag. Taller frames at narrower
pools widen the lag and the clamp with it (`stair_lag_for`).

Fast scrolls need more. A P frame has to look below the clamp when the page moves
up. When it moves down, the middle B frame, which reads the P, does. Each block of
the lookahead's motion field asks for the lag its vector needs. The P frame and its B
frames get the longest lag that, counted with the one below it, more than a twelfth of
the blocks ask for (`stair_lag_field`). A third of the blocks that need rows below them
is enough too, when that's at least a hundredth of the picture. These frames wait
longer for the frame they read, while the rest of the stream keeps its overlap.

Where hex isn't the search (`--preset slow` and above, or `--me umh`), that field
misses fast scrolls. There a block asks with its motion since the previous frame,
times the number of frames from one P to the next, unless its match in the field is as
good and costs under half of what intra does. A block that neither match suits doesn't
ask.

The frames left before a key frame become P frames once every frame they read is
finished, so they have no limit.

A reference B publishes row by row only if it got its own set of picture
buffers. Without one, as under a bitrate with a VBV, it takes over the half-pel
planes of the picture it replaces in the reference window. Its own later rows
may still be searching that picture. Those B frames publish all their rows once
their analysis is done. A run of 4 to 7 B frames needs that set to overlap at all.
Under any VBV, capped CRF included, it doesn't get one, so it codes one B frame or
pair at a time and the next P waits for the whole run.

The open-time lag is the one input to the bits that follows the pool width. The
`lag_threads` parameter (`--lag-threads N`) sizes it for a pool of at most N
threads while the pool still runs at full width, so a wider pool can write
the bytes of a narrower one. 0, the default, uses the real width. The cap
applies to each encoder instance's own pool, so with GOP-parallel workers it
compares against each worker's share of `--threads`, not the whole budget.

Auto threads use this. When auto resolves above 16, the CLI plans the GOP
split twice, for the real budget and for 16 threads, and sets each GOP's
`lag_threads` to the share the 16-thread plan gives that GOP. Its one-instance
paths and a library caller that leaves `threads` and `frame_threads` at 0 use
16. A caller that passes `yah264_threads_auto()` as `threads`, or splits it
over its own instances, sets `lag_threads` itself. An explicit `--threads`, a nonzero
`--lag-threads` or `--gop-threads` turns this off.

Without a VBV, all the B frames of a mini-GOP run at once, and so does the next
P. Each row waits only for the rows it reads in a P or a reference B that's still
running. A P frame with no B frames before it overlaps the same way. Up to 3
bursts are in flight, or 2 with more than 3 B frames (`stair_depth`). The
staircase needs B-pyramid and a pool. Some [direct modes](b-frames.md) turn it
off. Under a VBV the B frames of a run of 2 or 3 still overlap, but each burst
finishes before the next one starts. The exception is capped CRF with up to 3 B
frames, where two bursts can run at once if
[the buffer has room for both](rate-control.md#rate-control-under-frame-threading).
Under any VBV a P frame with no B frames before it still waits for every frame in
flight.

### GOP-parallel workers

The CLI splits `--threads N` into g GOP workers times k wavefront threads and
prints the split:

```
y264: encoded 250 frame(s) in 2 GOP(s) on 2 GOP-worker(s) x 4 frame-thread(s)
```

It sets `g = min(N, GOP count)` and `k = ceil(N / g)`, then caps each worker's
share at the picture's wavefront cap. GOPs come first because they have no
ramp triangles and no serial entropy tail. The wavefront fills the cores the
GOPs can't.

| case | how threads go out |
|---|---|
| one GOP per worker, GOPs of unequal length (a trailing partial GOP, or a cut-aware split) | the g x k budget goes greedily to the worker with the worst frames-per-thread, skipping workers already at the cap |
| more GOPs than workers | the queue hands out the longest GOPs first. Each gets `ceil(len * N / frames)` threads. That share finishes the longest GOP inside the throughput bound. One long shot can't become the wall while other cores idle |

At one frame thread a worker takes about 0.5 GiB at 1080p and 1.4 to 1.7 GiB
at 2160p. `--max-memory` caps the total and defaults to half of physical RAM.
When the workers won't fit, fewer run with wider wavefronts. The CLI says so
on stderr.

A GOP's bits depend on its thread share, so the split is part of the output.
Only the GOP table decides it. Output is written in GOP order however the
queue ran.

With no closed GOPs to split, `--open-gop` and `--intra-refresh` run one
instance with `--threads` on its wavefront. `--dump-recon` forces the
fully serial path and warns when it can't honor an explicit `--threads` above
1. See the [options reference](options.md) for other cases.

### Streaming input and its memory window

The parallel path reads input on its own thread and never holds the whole
clip, so title length doesn't limit what can be encoded. Workers release each
frame as soon as the encoder copies it into its lookahead ring. The encoder
keeps no pointer to the caller's buffer. Because a worker owns its GOP's frame
range outright, nothing needs reference counting.

| input | how it's read | store size |
|---|---|---|
| file (seek reader) | takes the frame count from the file length because a Y4M frame is a fixed-size record. The GOP table is known before the first read. Every frame header is checked against the first and a mismatch fails loudly. Reads in display order until the schedule is published, then GOPs as workers get them. A GOP stays at most 16 frames ahead of its worker | about `(GOPs in flight + 1) x 16` frames at any length: 272 frames (0.6 GiB) for a ten-minute 1920x818 title at 16 threads |
| pipe | display order; above one thread, early dispatch hands GOPs out as the reader reaches them | `(--threads + 1) x --keyint` frames, narrowed to read-ahead once workers start; above 1080p, at most an eighth of physical RAM or 8 GiB, whichever is lower, and never below two GOPs |

A piped encode without `--frames`, or with a `--frames` above the input's
length, doesn't know its GOP count, so its last GOPs keep the shared width.
Under a capped VBV its real last GOP also still runs the buffer handoff.

Frame slots live in fixed 512-frame segments, not one growing array, because
the reader grows the store while workers index into it. A read error after
the first GOP is written leaves bytes on disk. The exit code reports it.

The cut-aware split (`--cut-split`, `--shot-crf`, or a `--plan` or `--qpfile`
that forces a keyframe) reads a file twice. A scan pass keeps one byte per
frame and drops the pixels. Then the normal streaming encode runs on the GOP
table it found.
`--scan-out` and `--scan-in` reuse a scan. A pipe can't be read twice, so
these modes hold piped input whole up to the memory limit (half of physical
RAM, `Y264_MAX_INPUT_MB`) and refuse past it.

Every streamed path writes the same bitstream a whole-input read would:

| check | result |
|---|---|
| CQP, CRF, ABR and capped VBR at 1 to 8 threads | all 96 cells match byte for byte |
| sweeps up to 18 threads | match |

### Repeatability

Two runs of one configuration at `--threads 1` must be byte-identical. That's a
hard gate. Above one thread, output may differ across runs and thread counts,
and checks on it only warn. The correctness gate stays hard at every thread
count: the reconstruction matches the reference decoders.

Threaded output differs from serial by design: at `--threads 1` the encoder
turns on a single-thread quality mode (`stq` in `src/encoder/mbcode.h`) that
drops the early-termination speed trades in motion search and partition
choice. A threaded encode usually repeats at a fixed thread count, but since
nothing promises it, an optimization that breaks the repeat can still ship.

### Thread count and quality

yah264's output depends on `--threads`. At one thread it's the same
bitstream on the EPYC, the Xeon and Graviton4.

At 1080p, 32 threads had no measurable bit cost against 16 on one-GOP
clips and cost 0.1% on a two-GOP one. 24 threads cost nothing on riverbed and
sunflower. At 4K, 32 threads cost 0.7%. x264 loses more at 4K and at 48 threads. The table gives PSNR BD-rate
against 16 threads, where a positive figure means more bits for the same
quality.

| clip | yah264, 32 threads | x264, 32 threads | x264, 48 threads |
|---|--:|--:|--:|
| riverbed 1080p | +0.00% | +0.01% | +0.01% |
| pedestrian 1080p | +0.00% | +0.09% | +0.14% |
| sunflower 1080p | +0.00% | -0.16% | +1.02% |
| sunflower 1080p, two GOPs | +0.10% | | |
| Big Buck Bunny 4K | +0.68% | +2.06% | +2.69% |

Above 16 threads, quality drops on the 4K clip: about 0.7% for yah264 at 32 threads
and 2% to 3% for x264. At 1080p the loss is 0.1% or less for yah264, and up to
1% for x264 at 48 threads. Past 16 vCPUs, more vCPUs never change yah264's
auto output: auto runs up to 24 threads but sizes the lag for 16.

### Cloud machines

The parity rows run both encoders on vCPUs fixed with `taskset`, whole cores
first, with the y4m feeder on the other vCPUs. The last row runs auto threads on
the whole 32-vCPU machine. x264 always picks its own thread count, because it's
slower with one thread per vCPU and giving both encoders the same count would
flatter yah264. Each figure is yah264's wall time over x264's at the same file
size, so under 1.00 means yah264 finished first. The two files differ by less
than 2% in size. On x86 each column limits both encoders to that tier. The Xeon
ran on an m7i, which has the same Xeon 8488C as a c7i.

These are medians over three 1080p clips (sunflower, pedestrian_area and
riverbed) and one 4K clip (Big Buck Bunny):

| vCPUs | EPYC 9R14, AVX-512 | EPYC 9R14, AVX2 | EPYC 9R14, SSE4.2 | Xeon 8488C, AVX-512 | Xeon 8488C, AVX2 | Xeon 8488C, SSE4.2 | Graviton4 |
|---|--:|--:|--:|--:|--:|--:|--:|
| 1 | 0.70 | 0.72 | 0.75 | 0.73 | 0.72 | 0.76 | 0.59 |
| 2 | 0.70 | 0.71 | 0.75 | 0.77 | 0.77 | 0.79 | 0.57 |
| 4 | 0.70 | 0.70 | 0.75 | 0.78 | 0.77 | 0.79 | 0.57 |
| 8 | 0.72 | 0.72 | 0.76 | 0.79 | 0.78 | 0.80 | 0.57 |
| 16 | 0.78 | 0.78 | 0.82 | 0.84 | 0.82 | 0.83 | 0.58 |
| whole machine, auto | 0.84 | 0.81 | 0.85 | 0.80 | 0.75 | 0.79 | 0.57 |

The lead depends on the frame size. On 16 vCPUs, these are medians over 2 to 4
short clips of each size:

| 16 vCPUs, by size | EPYC 9R14, AVX-512 | EPYC 9R14, AVX2 | Xeon 8488C, AVX-512 | Xeon 8488C, AVX2 | Graviton4 |
|---|--:|--:|--:|--:|--:|
| CIF | 0.69 | 0.69 | 0.70 | 0.71 | 0.55 |
| 720p | 0.84 | 0.85 | 0.87 | 0.85 | 0.65 |
| 1080p | 0.79 | 0.78 | 0.85 | 0.82 | 0.60 |
| 4K | 0.72 | 0.71 | 0.80 | 0.81 | 0.56 |

With only SSE4.2, the 1080p figure is 0.83 on the EPYC and 0.84 on the Xeon.

yah264 wins on every clip in these rows. The closest is riverbed on the whole
machine, at 0.98 with SSE4.2 on the EPYC. The ratio is worse on x86 for the two
reasons the [SIMD notes](simd.md) give: x264's x86-only assembly, and yah264's
higher instructions per cycle on Neoverse-V2.

Our goal is for x86 to match Graviton4. The next table divides yah264's own wall
time on each x86 machine by its wall time on Graviton4, as medians over the same
four clips. The EPYC is compared at the same vCPU count. Because the Xeon has
two vCPUs per core, we judge it per physical core: N Xeon cores on 2N vCPUs
against N vCPUs on Graviton4. Under 1.00 means x86 finished first.

| Graviton4 vCPUs | EPYC, AVX-512 | EPYC, AVX2 | EPYC, SSE4.2 | Xeon per core, AVX-512 | Xeon per core, AVX2 | Xeon per core, SSE4.2 |
|---|--:|--:|--:|--:|--:|--:|
| 1 | 0.92 | 0.94 | 1.05 | 0.81 | 0.82 | 0.91 |
| 2 | 0.96 | 0.97 | 1.09 | 0.81 | 0.81 | 0.90 |
| 4 | 0.98 | 0.99 | 1.12 | 0.90 | 0.90 | 0.99 |
| 8 | 1.07 | 1.08 | 1.20 | 0.93 | 0.94 | 1.02 |
| 16 | 1.20 | 1.22 | 1.33 |  |  |  |
| whole machine | 1.30 | 1.31 | 1.40 | 1.55 | 1.55 | 1.66 |

With AVX-512 or AVX2, the EPYC matches Graviton4 at 1 to 4 vCPUs. It's ahead on
the three 1080p clips and 2% to 5% behind on the 4K one. With only SSE4.2 it's
5% to 12% behind there. On both wider tiers the Xeon is faster than Graviton4 at
1 to 4 cores and about level at 8, where it trails on riverbed and the 4K clip.
Its 16 cores take all 32 vCPUs, so they appear only in the whole-machine row,
against Graviton4's 32.

Another set of runs on the same machines moved some x86 figures. With AVX-512,
the EPYC at one vCPU came out at 0.98 instead of 0.92, and the Xeon at 8 cores
at 1.04 instead of 0.93. Graviton4's own times stayed within 2%.

Clips of 10 to 20 seconds give start-up and the last frames more weight than a
real title does. This table has the same comparison on two 1080p clips of about
two minutes each:

| Graviton4 vCPUs | EPYC, AVX-512 | EPYC, AVX2 | Xeon per core, AVX-512 | Xeon per core, AVX2 |
|---|--:|--:|--:|--:|
| 4 | 1.03 | 1.02 | 0.84 | 0.85 |
| 8 | 1.03 | 1.04 | 0.87 | 0.88 |
| 16 | 1.08 | 1.07 |  |  |

These rows miss:

- **At 8 and 16 vCPUs the EPYC takes 7% and 20% longer than Graviton4.** On the
  1080p clips most of that is threads waiting, because the EPYC uses at most 5%
  more CPU time. On the 4K clip it also uses 12% to 13% more CPU time. The
  two-minute clips are closer, at 3% and 8%, though at 16 one trails by 14% and
  the other by 1%.
- **The whole EPYC takes 1.30 times as long as the whole Graviton4.** Auto runs
  up to 24 threads with 16 threads' bytes, and the EPYC's threads span several
  L3 domains. A row that reads cells written in another domain runs at a higher
  CPI.
- **With only SSE4.2, the EPYC takes 5% to 12% longer at 1 to 4 vCPUs.**

Whole-machine runs last six seconds or less, and repeats differ by up to 5%. Two
machines of one type differ too. In a separate pair of runs, the slower one took
up to 7% longer, and up to 14% longer on the whole machine.

The plan is to cut the waiting at 8 and 16 vCPUs, and to keep the other
cross-domain reads local (reference frames and the helper threads that aren't
bound yet).

## What we chose and why

| choice | why | measured |
|---|---|---|
| auto ceiling of 24, lag sized for 16 | Past a point the picture's critical path bounds the wavefront, and on asymmetric chips the last cores are efficiency cores. Sizing the lag for 16 keeps auto's bytes, so the extra threads cost no bits. | On 32-vCPU EPYC, Xeon and Graviton4 machines, 24 threads was the fastest or tied of 16, 20, 24 and 32. Whole-machine auto took 10% to 12% less wall time than at 16, with the same bytes |
| auto counts every perf level | | All 18 cores beat 12 at 1080p, on y4m input and on in-process mp4 decode |
| auto resolved in the library | A caller that sets only `threads = 0` gets a threaded encode without counting cores. One exported number keeps the CLI, ffmpeg and library callers from drifting apart. | |
| GOP parallelism stays in the caller | Inside one handle it would need whole-GOP input buffering, split rate control and output reordering. | On 1080p one instance with a wide wavefront beat a GOP split on wall and spent 4.6% fewer bits, because the split forced keyframes |
| k=2 wavefront cap on narrow frames | More workers at CIF: 12 against 7 for k=1. | +7.9% on foreman, +3.7% on bus, +3.1% on stefan |
| entropy as a trailing serial pass | It's the only raster-ordered state. Because nothing downstream of analysis needs bits, the next frame's analysis overlaps it. | |
| `predict_prev_qp` pricing at every width | Output can't depend on where rows split. | +0.00% BD against the true chain |
| `--threads 1` quality mode | A serial encode has the speed margin. | Turning the trades off costs about 6% wall for 0.4% fewer bits |
| greedy split keeps the g x k total | Wavefront ramp gaps let a sleeping worker free its core. | Trimming the oversubscribed total down to N read 0.89x on an 8-GOP clip |
| per-frame input retirement | Fewer page faults. | Holds 17 frames against 300 for whole-GOP retirement, on 300 frames at 18 threads. About 3% faster |
| frame buffers carved from 32 MB blocks and reused | A fresh buffer per frame made the reader thread fault in every 4 KB page of the input. The blocks ask for 2 MB pages. | One 4K encode at medium: 2% less wall with 8 and 16 threads on the EPYC and 1% to 2% less on Graviton4. At 720p and 1080p, up to 4% less with 16 |
| seek reader for files | The store is bounded by construction. The in-order reader let a starving worker drag it far ahead. | 0.6 GiB of store on a ten-minute title against 6.6 GiB for the in-order reader |
| workers bound to their L3 domain, rows kept in the domain of the row above | Row r reads what row r-1 just wrote. | On the EPYC at 16 threads: 3.4% less wall on pedestrian and 2.7% on riverbed, 3% to 5% less CPU. At 8 threads over two domains: 6.6% and 6.0% less wall. Binding alone was within noise at 16 threads. Machines with one L3 don't change |
| a pool narrower than its CPU mask bound to L3 domains until its CPUs are contended | Its rows stay in one cache, and encodes that land on the same domain separate again. | On the EPYC with 32 vCPUs, one 8-thread encode alone: 9% less wall on riverbed and 6% less on pedestrian at medium, 10% less on riverbed at veryfast. Under an 8-CPU quota at medium: 8% and 7% less. Four at once on riverbed: 13% less at medium, 11% less at veryfast. An encode that runs as two GOP encoders lets go and doesn't change |
| a row starts several cells behind the row above | It stalls less often behind a slightly slower row above. | 2.1% to 2.4% less wall with 4 threads at veryfast, and 0.5% to 1.4% less with 8 at veryfast and medium. No gain with 16 |
| the worker that finishes a row deblocks and publishes it | A separate thread for that had to be woken for every row, on CPUs the workers already fill. | 0.7% to 1.5% less wall with 8 threads at veryfast, and 1.6% to 3.2% less with 16. No gain with 4 |
| a reference B publishes its rows too | The B frames that read it start 4 rows behind it. They used to wait for its whole analysis. | 1% to 2% less wall at veryfast with 2 to 8 threads |
| every B frame of a run at once, up to 7 | A run of 4 to 7 went one B frame or pair at a time, and the next P waited for all its reference B frames. | At medium with `--bframes 7`, uncapped CRF and 16 threads: 16% to 20% less wall at 720p, 10% to 13% at 1080p, 4% to 17% at 4K and 32% to 51% at CIF. Some clips gain nothing, such as riverbed at 1080p. Peak memory over a whole clip is 7% to 35% lower from 720p up. Under a VBV, runs of 4 to 7 still go one B frame or pair at a time |
| a P frame with no B frames before it overlaps too | It used to wait until every frame before it was finished. | Riverbed at 1080p, where medium picks almost no B frames, with 16 threads: 18% less wall on the EPYC and 16% less on Graviton4, for about 55 MB more memory |
| two bursts at once under capped CRF | With one burst at a time the pool had no work at all for 15% to 22% of an 8-thread encode, and workers were busy 50% to 61% of the time against 66% to 77% without the cap. | At veryfast through ffmpeg, with the row above and the wider reference window: 2% to 5% less wall with 2 threads, 7% to 9% with 4 and 12% to 15% with 8. It takes about 120 MB more memory at 1080p |
| a published row wakes one worker | Waking every idle worker for one ready row sends the rest back to sleep, on CPUs the running rows need. | At veryfast on the EPYC and Graviton4, 4% less wall with 16 threads and 6% to 9% less with 24. No gain with 8, or on the Xeon with 16 |
| rows claimed in pairs when workers lose CPU time to other threads | A preempted worker stalls every row below it, and pairs halve the handoffs between threads. | Two 8-thread encodes on the same 8 CPUs: 1.2% to 2.1% less wall. One beside a process on half of its 8 CPUs: 3.7% to 4.7% less |
| a stalled row leaves its worker | Workers slept in the middle of a row while rows of other frames were ready. | At medium with 16 threads, uncapped CRF: up to 5% less wall on the EPYC at 720p and 1080p, and 1% to 5% less on Graviton4. Four 8-thread encodes on the same 8 CPUs claim their rows in pairs, so nothing changes there |
| the lookahead's and mb-tree's rows start up to 15 columns behind at 4K | With 16 threads they started 2 columns behind the row above. | Three 4K clips at medium with 16 threads: up to 2.4% less wall on the EPYC and 1% to 3% less on Graviton4. With 24 and 32 threads it took up to 4% more on the EPYC, so it's off above 16 |
| the next anchor's mb-tree computed while the current burst is coded | The thread that launches the bursts spent 12% to 19% of a capped encode on it with 8 and 16 threads, while most of the pool was idle. | Games at 1080p, veryfast, capped CRF, EPYC and Graviton4: 11% to 12% less wall with 8 threads and 16% to 19% less with 16. Without a cap, riverbed took 2% to 3% less with 8 threads and games changed by 2% at most. With 16 threads on the EPYC, veryfast took 1% to 3% more |
| one B run of spare slots in the lookahead ring | The mb-tree computed ahead reads frames the encoder has popped. Without spare slots each new input waited for it. | At medium with 16 threads on the EPYC: 3% less wall on a static 720p clip and on one 4K clip, 2% on riverbed, and within 1% on six others. Within 1% on Graviton4. It takes 20 to 50 MB more memory at 720p, 25 to 65 MB at 1080p and up to 170 MB at 4K. Under a VBV the ring has none |
| a thread that submits bands to the pool runs some of them | The workers come only when they finish a row. | At veryfast without a cap, up to 2% less wall with 16 threads. Under a cap, 1% more on the EPYC with 16 and no change elsewhere |
| the lookahead counts each frame's flat blocks, and the launching thread skips copies and sums it doesn't need | Every slice read the whole source frame for the count, with the pool idle. | Capped veryfast: 2% to 3% less wall with 8 and 16 threads, 1% to 2% less CPU |
| the lookahead ring's small planes and costs in one block, each quarter-pel plane set from the shared pool in another | At 4K and 8 bits a half-size plane is just under 2 MB, so none of them could use a 2 MB page alone. | At medium from 720p to 4K, 2% less wall on the EPYC with 8 and 16 threads, and 1% less on Graviton4 |
| one cache line per row counter, read again only when the last value isn't enough, and the lookahead's half-size planes handed on instead of copied | Each macroblock's store took the line from the workers on the rows around it. An earlier test of 128-byte counters alone changed nothing. | Both together, three 4K clips at medium with 16 threads on the EPYC, the Xeon and Graviton4: up to 2% less wall, and 0.2% to 1.6% less CPU |
| on Linux, while a picture above 1080p is coded, arrays from 32 KB to 2 MB on shared 2 MB pages, and a freed one kept for the next request of its size | The open 4K encoders hold about 1 GB of them. A 4 KB page that is read before it is written costs an interrupt to every CPU the process runs on. | Three 4K clips at medium with 16 threads on the EPYC, the Xeon and Graviton4: 0.3% to 2.7% less wall and 0.8% to 3.2% less CPU, with peak memory within 4%. At 720p and 480p the memory cost would be 9% to 25% |

## What didn't work

| idea | why not |
|---|---|
| auto = performance cores only | Lost to all cores on both input types. The reading that favored it was I/O-bound on an external drive. |
| more workers than the cap | Extra workers contend for a diagonal that can't feed them. 18 threads at CIF was 6 to 11% slower than 8. |
| k=3 frame overlap in the cap | 16 workers at CIF, measured worse than 12. |
| staircase lag below 4 rows | Reads unwritten rows. The output is unsound. It was worth only 1.01x on CIF. |
| a minimum per-GOP thread share | Any floor takes threads from the long GOP and gives them to short ones that can't use them. Swept 1 to 6 at 18 threads. |
| true-chain `mb_qp_delta` pricing | Makes output depend on the row split under mb-tree, AQ or CRF. |
| frame-parallel model with in-flight RC | Rate control that plans against a peer's predicted size depends on thread count by construction. |
| holding the whole input | 1.56 MB resident per frame of 720p clip. A two-hour 1080p title needed 501 GiB. The input memory limit is never raised. The input is chunked instead. |
| waiting on a pipe for the GOP count | A serial read of the whole window before any GOP starts. Early dispatch is the default above one thread. One thread still waits. |
| malloc tunables against TLB shootdowns | Cut the shootdown interrupts by 66% to 78%. Wall time stayed flat. |
| binding a narrow pool to its L3 domains for good | One encode alone gained 8% to 13% in most cases, but four encodes sharing an EPYC often picked the same domain and took about 40% longer. |
| binding a pool wider than half its CPU mask | 24 threads on 32 vCPUs took 8% less wall on riverbed at medium, but 0.6% more at veryfast. |
| using the lost time of the rows to tell when a bound pool's CPUs are contended | An encode alone under a CPU quota lost as much as encodes that shared a domain. |
| spinning an idle worker, or signaling it after the pool lock is dropped | Together they cut futex calls by 62% on a Zen 4 mini PC. Wall time stayed within noise there, on the EPYC and on Graviton4. |
| thread priorities, or pinning each worker to one CPU | Neither helped on the EPYC. |
| waking a stalled row's worker on a CPU the pool sees as free | 4% less wall with 8 threads on an idle EPYC. The pool sees only its own workers, so beside a busy process on a Zen 4 mini PC 4 threads took 5% to 61% more. |
| the existing thread-split knobs on the EPYC | None closed the gap without helping Graviton4 as much. |
| moving the serial driver work onto the pool, to close the x86 ratio gap to x264 | The driver takes the same share on both architectures, so both would gain alike. It stays a speed item for 16 vCPUs and up. |
| a fixed start lead of 8 macroblocks | 3% to 7% more wall at 16 threads, where eight macroblocks per row no longer fit the picture. |
| deblocking and publishing inside a row's last macroblock | The row below waits for that macroblock. At veryfast with 16 threads it took 8% more wall than doing the work after it. |
| paired rows on every frame | An encode alone on its CPUs took 1% to 3% more wall at medium with 8 threads, and up to 6% on riverbed. It gained nothing at veryfast. |
| 15 columns of start lead for the lookahead below 4K, or with one frame in flight | With 16 threads at medium on Graviton4, riverbed at 1080p took 4% more wall. A 4K clip with `--bframes 0` took 6% more. |
| pairing only while no worker is idle, or only the top of the frame | Up to 4% more wall and 7% more CPU than pairing every row, likely because a single row below a pair keeps catching up with it. |
| leaving a stalled row under a VBV, or only when no worker is idle | With a VBV, medium and 32 threads, a 4K clip took 3% more wall on the EPYC and Graviton4, though a 1080p clip took 1% less. Leaving only when no worker is idle took 3% to 4% more at 4K. |
| mb-tree split over the pool by rows and bands below 2160p | No less wall at 1080p on Graviton4 with 8 or 16 threads, for 1% more CPU. |
| the lookahead's quarter-pel planes built in bands on the pool | No less wall at veryfast, for 1% to 2% more CPU on the EPYC. |
| storing a reference's co-located motion in chunks on the pool | About 1% less wall on riverbed at medium with 16 threads on Graviton4, and inside the noise everywhere else. |
| the lookahead's motion search in groups of four rows, from 8 threads up | At medium with 16 threads, about 2% less wall on the EPYC and 1% less on Graviton4, up to 5% on a static 720p clip and nothing at 4K. No gain with 8 threads on the EPYC. It took 1% more on the EPYC with one thread at superfast. Groups of eight took a further 0.5% to 1% off, inside the noise. |
| keeping the EPYC's idle CPUs out of deep sleep (C2) | Wall time stayed within 3% on every clip with 8 and 16 threads, with no pattern. |
| two B runs of automatic lookahead lead | At veryfast without a rate cap, 1% to 4% less wall with 16 threads. At medium with 16 threads, up to 8% less on the EPYC and up to 4% less on Graviton4, with no gain on several clips. Nothing with 8 threads or under a cap, and it costs four more frames of latency. `--sync-lookahead 8` gets it. |

## Open questions

- **Does the CLI's GOP-first split still earn its keep?** On 1080p one instance
  with a wide wavefront beats it on wall and bits, and forcing g from 1 to 4
  at CIF read flat. Yet every planned encode still goes through GOP workers.
  GOPs may win on long titles with many more GOPs than threads. Nobody has
  measured that against one instance.
- **Row-level VBV.** Not built. If it is, its QP moves must come from the
  analysis pass's committed estimates in fixed row order, never from actual
  bits mid-frame.

## Measuring it

- **Print cores next to wall.** An encode stuck on one core just looks slow.
  It gives correct output with no error. A harness that always passes
  `-threads` never runs the default path, so test the default too.
- **`Y264_GOP_FORCE_G` and `Y264_GOP_FORCE_K` change the bytes,** because a
  GOP's bits depend on its share. A forced split is a different stream as well
  as a timing arm. Only dev_knobs builds read them.
- **`/usr/bin/time -l` gives peak footprint.** When a whole-input buffer goes
  away, check for a per-open leak it was hiding.
- **Run determinism checks on a loaded box** with spinners, since an idle box
  runs the threaded path the same way every time. Gate the non-default modes
  too (`ARGS=` on `scripts/determ_repeat.sh`), and count distinct md5s
  instead of reading pass/fail, as in the [instruments catalog](instruments.md)
  recipe.
- **Time against local disk.** A source on an external drive makes I/O the
  limit and can turn a thread-count reading upside down.
- **`Y264_L3_SCHED` and `Y264_L3_FAKE` test the cache-domain scheduling** in
  dev_knobs builds. `Y264_L3_SCHED` is 0 for off, 1 to bind only, 2 to
  steer rows only and 3 for both; adding 4 to a steering value homes the
  lookahead's and MB-tree's jobs, and adding 8 lets a pool narrower than the
  mask bind until its CPUs are contended. 15, all four, is the default.
  `Y264_L3_FAKE=N` splits the mask into N domains, which lets a machine
  with one L3 run the code. `Y264_NTP_PROF=1` prints how many row claims
  follow a row from another domain, how many home-job claims ran outside the
  home, and whether a narrow pool kept its binding.
- **`Y264_NTP_LEAD=N` fixes the start lead** in dev_knobs builds. 2 is the
  earliest start. `Y264_NTP_PAIR` is 0 for single rows and 1 for pairs on every
  frame. `Y264_NTP_PARK=0` makes a stalled row keep its worker.
- Daytime speed work is judged by instruction counts and CPU-seconds
  (`scripts/instr-ratio.sh`). `scripts/stress_threads.py` and
  `scripts/tsan_catch.sh` are the hang and race gates.
