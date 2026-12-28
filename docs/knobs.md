# The Y264_* knob census (generated -- edit scripts/knob_census.py OVERRIDES, not this file)

Regenerate: `python3 scripts/knob_census.py`. CI check: `--check`.

These are read only in a build configured with `-Ddev_knobs=true`. A default build reads just the ones the CLI sets to pass its own options down (src/common/env.h) and the CLI's two memory bounds, `Y264_MAX_INPUT_MB` and `Y264_STREAM_WINDOW`. Its CLI refuses to encode when any other is set.

The three tiers mean this:

- default: shipped behavior. The knob is its escape.
- instrument: measurement machinery. The [instruments catalog](instruments.md) lists one once it has produced a result.
- arm: a default-off gate still being priced. A refuted arm is removed. The local refused index records its verdict and the commit that removed it.

## default (70)

| knob | default | reader |
|---|---|---|
| `Y264_2PASS_MT` | 1 | cli/yah264_cli.c:8101 |
| `Y264_ABR_QCOMP` | 0.6 | src/encoder/rate.c:3985 |
| `Y264_ABR_TOL` | = param | src/encoder/encoder.c:5740 |
| `Y264_ABR_VBVOV` | 0.25 | src/encoder/rate.c:4006 |
| `Y264_AQ_D8` | 1 | src/encoder/mbcode.c:321 |
| `Y264_AQ_DARK` | 6.0 | src/encoder/mbcode.c:401 |
| `Y264_AQ_DARK_B0` | 0.08 | src/encoder/mbcode.c:402 |
| `Y264_AQ_DARK_B1` | 0.20 | src/encoder/mbcode.c:403 |
| `Y264_AQ_DARK_M` | 64 | src/encoder/mbcode.c:401 |
| `Y264_AQ_DARK_S0` | 0.35 | src/encoder/mbcode.c:403 |
| `Y264_AQ_DARK_S1` | 0.50 | src/encoder/mbcode.c:404 |
| `Y264_AQ_DARK_V` | 16 | src/encoder/mbcode.c:402 |
| `Y264_AQ_DC` | = rate mode: 1.3 uncapped CRF, 1.04 capped CRF or bitrate target | src/encoder/encoder.c:6601 |
| `Y264_AQ_FADE` | 0.2 (0 = off) | src/encoder/mbcode.c:404 |
| `Y264_AQ_FADE_N` | 6 | src/encoder/mbcode.c:405 |
| `Y264_AQ_MODE` | 2 | src/encoder/mbcode.c:289 |
| `Y264_B8_DIRECT` | 1 | src/encoder/mbcode.c:7848 |
| `Y264_B8_QGATE` | 10 | src/encoder/mbcode.c:8022 |
| `Y264_BAND_ROWS` | 2 | src/encoder/mbcode.c:6244 |
| `Y264_BSKIP_SCREEN` | 1 | src/encoder/encoder.c:5252 |
| `Y264_B_8X8` | 1 | src/encoder/mbcode.c:7839 |
| `Y264_B_SKIP_EXIT` | 1 | src/encoder/mbcode.c:4035 |
| `Y264_CDC_LAM` | 64 | src/encoder/mbcode.c:4344 |
| `Y264_CDC_RD` | 1 | src/encoder/mbcode.c:4350 |
| `Y264_CRF_CPLX` | 1 | src/encoder/rate.c:3976 |
| `Y264_CRF_LEVEL` | 2.3 | src/encoder/rate.c:729 |
| `Y264_DARK_IADMIT` | 12 | src/encoder/encoder.c:5288 |
| `Y264_DARK_SKIPLIFT` | 16 | src/encoder/encoder.c:5304 |
| `Y264_DARK_SKIPLIFT_P` | = Y264_DARK_SKIPLIFT / 2 | src/encoder/encoder.c:5307 |
| `Y264_DARK_SURV` | 1 | src/encoder/encoder.c:5289 |
| `Y264_DCTDEC` | 1 | src/encoder/mbcode.c:4863 |
| `Y264_DIRECT_AUTO` | -1 | src/encoder/encoder.c:597 |
| `Y264_DZ_INTER` | -1 | src/dsp/transform.c:847 |
| `Y264_DZ_INTRA` | -1 | src/dsp/transform.c:846 |
| `Y264_FAST_PSKIP` | 1 | src/encoder/mbcode.c:6141 |
| `Y264_FLAT_SKIP_DC` | 1 | src/encoder/mbcode.c:11956 |
| `Y264_GPQ_CONSUME` | 1 | src/encoder/encoder.c:9262 |
| `Y264_L3_SCHED` | 15 | src/common/threadpool.c:1370 |
| `Y264_MBSUMS` | = the ring and the B runs still coding | src/encoder/encoder.c:6721 |
| `Y264_MBT_BLEG_REUSE` | 1 | src/encoder/encoder.c:9252 |
| `Y264_MBT_BREF` | 1 | src/encoder/encoder.c:299 |
| `Y264_MBT_PAIR_SCALE` | 1 | src/encoder/encoder.c:8441 |
| `Y264_ME_AGREE` | 1 | src/encoder/motion.c:212 |
| `Y264_ME_MINW` | 1920 | src/encoder/motion.c:210 |
| `Y264_NTP_LEAD` | = the start-lead rule | src/common/threadpool.c:1569 |
| `Y264_NTP_PAIR` | -1 | src/common/threadpool.c:1571 |
| `Y264_NTP_PARK` | 1 | src/common/threadpool.c:1573 |
| `Y264_PART_EARLYTERM` | 4 | src/encoder/mbcode.c:6180 |
| `Y264_PSY_DARK` | 5.0 | src/encoder/mbcode.c:935 |
| `Y264_P_INTRA_CABAC` | 1 | src/encoder/mbcode.c:12523 |
| `Y264_QPEL_SKIPQ` | 96 | src/encoder/motion.c:222 |
| `Y264_RCP_LAG` | 1 | src/encoder/encoder.c:520 |
| `Y264_RC_CARRY` | 1 | cli/yah264_cli.c:2203 |
| `Y264_SKIP_CLIFT` | 1 | src/encoder/mbcode.c:11728 |
| `Y264_STAIR_BDEPTH` | 1 | src/encoder/encoder.c:416 |
| `Y264_STAIR_TDIR` | 1 | src/encoder/encoder.c:652 |
| `Y264_STAIR_WIDE` | 1 | src/encoder/encoder.c:453 |
| `Y264_STQ` | -1 | src/encoder/encoder.c:942 |
| `Y264_TP_CPLXBLUR` | 20.0 | src/encoder/encoder.c:6225 |
| `Y264_TP_IPF` | 1.4 | src/encoder/encoder.c:6228 |
| `Y264_TP_PBF` | 1.3 | src/encoder/encoder.c:6229 |
| `Y264_TREL_SMOOTH_V` | 8 | src/encoder/mbcode.c:2238 |
| `Y264_UMH_RANGE` | 16 | src/encoder/motion.c:769 |
| `Y264_VBV_LAG` | 1 | src/encoder/encoder.c:739 |
| `Y264_VBV_LOW` | 0.25 | src/encoder/rate.c:722 |
| `Y264_VBV_PLAN` | 1 | src/encoder/rate.c:720 |
| `Y264_VBV_POSTI` | 1.0 | src/encoder/rate.c:721 |
| `Y264_W2` | = pool present | src/encoder/encoder.c:6745 |
| `Y264_WF_CAPK` | -2 | src/encoder/encoder.c:4332 |
| `Y264_WP_FINE` | 1 | src/encoder/encoder.c:1470 |

## instrument (58)

| knob | default | reader |
|---|---|---|
| `Y264_ADME_LOG` | 0 | src/encoder/encoder.c:7557 |
| `Y264_ASM_OFF` | 0 | src/common/cpu.c:221 |
| `Y264_B8_STAT` | 0 | src/encoder/mbcode.c:7912 |
| `Y264_BLATE_STAT` | ? | src/encoder/encoder.c:6459 |
| `Y264_BPROF` | 0 | src/encoder/mbcode.c:8795 |
| `Y264_BPROF2` | 0 | src/encoder/mbcode.c:8221 |
| `Y264_CABAC_TRACE` | ? | src/encoder/cabac.c:51 |
| `Y264_DBG_SEEK_SKIP` | -1 | cli/yah264_cli.c:2849 |
| `Y264_DIAG_COLWATCH` | 0 | src/encoder/mbcode.c:38 |
| `Y264_DIAG_DIRECTOK` | 0 | src/encoder/mbcode.c:39 |
| `Y264_DIAG_NOHPEL` | 0 | src/encoder/motion.c:315 |
| `Y264_DIAG_TDIRLIM` | 0 | src/encoder/mbcode.c:37 |
| `Y264_DIRECT_LRVOTE` | 0 | src/encoder/encoder.c:8563 |
| `Y264_DIRECT_PERMB` | -1 | src/encoder/encoder.c:547 |
| `Y264_DIRECT_SCORE` | 0 | src/encoder/encoder.c:2699 |
| `Y264_DIRECT_WHY` | 0 | src/encoder/encoder.c:2681 |
| `Y264_EST_FROZEN` | 0 | src/encoder/mbcode.c:6083 |
| `Y264_EST_SCRTRACE` | 0 | src/encoder/mbcode.c:5107 |
| `Y264_EST_TWICE` | 0 | src/encoder/mbcode.c:6051 |
| `Y264_GOP_FORCE_G` | ? | cli/yah264_cli.c:4884 |
| `Y264_GOP_FORCE_K` | ? | cli/yah264_cli.c:4894 |
| `Y264_GOP_TRACE` | ? | cli/yah264_cli.c:5147 |
| `Y264_GPQ_WARMUP` | 24 | src/encoder/gpu.c:104 |
| `Y264_GPU_PHASEA` | 0 | src/encoder/gpu.c:44 |
| `Y264_HEX_ORACLE` | 0 | src/encoder/motion.c:743 |
| `Y264_L3_FAKE` | 0 | src/common/cpu.c:475 |
| `Y264_LA_BUF` | ? | src/encoder/encoder.c:979 |
| `Y264_LA_STAT` | ? | src/encoder/encoder.c:6840 |
| `Y264_LRSUB_CENSUS` | 0 | src/encoder/encoder.c:7857 |
| `Y264_LRSUB_PROBE` | 0 | src/encoder/encoder.c:7916 |
| `Y264_MBTREE_OFF` | = param | src/encoder/encoder.c:6367 |
| `Y264_MBTREE_STRENGTH` | = 5*(1-qcomp)*0.7, 1.4 at qcomp 0.6 (fallback path 2.0) | src/encoder/encoder.c:9401 |
| `Y264_MBT_DEPFLOOR` | = param | src/encoder/encoder.c:5317 |
| `Y264_MBT_MISSWHY` | 0 | src/encoder/encoder.c:9280 |
| `Y264_MBT_PLAY` | ? | src/encoder/encoder.c:10276 |
| `Y264_MBT_REC` | ? | src/encoder/encoder.c:10276 |
| `Y264_MBT_SPLIT` | 0 | src/encoder/encoder.c:9269 |
| `Y264_MEREUSE_TRACE` | 0 | src/encoder/mbcode.c:6653 |
| `Y264_ME_ETSTAT` | 0 | src/encoder/motion.c:271 |
| `Y264_NTP_PROF` | 0 | src/common/threadpool.c:68 |
| `Y264_PSY_FLAT_LOG` | 0 | src/encoder/encoder.c:7550 |
| `Y264_QP_TRACE` | 0 | src/encoder/encoder.c:3346 |
| `Y264_RC_PLAY` | ? | src/encoder/rcreplay.h:167 |
| `Y264_RC_PLAY_K` | 1.0 | src/encoder/rcreplay.h:187 |
| `Y264_RC_REC` | ? | src/encoder/rcreplay.h:167 |
| `Y264_SIMD_FORCE` | unset | src/common/cpu.c:216 |
| `Y264_SKIP_ORACLE` | ? | src/encoder/skiporacle.c:35 |
| `Y264_SKIP_ORACLE_AT` | pre | src/encoder/skiporacle.c:47 |
| `Y264_SKIP_ORACLE_SIDE` | ? | src/encoder/skiporacle.c:37 |
| `Y264_THREAD_PROF` | 0 | src/encoder/encoder.c:116 |
| `Y264_TYPE_ORACLE` | ? | src/encoder/encoder.c:10592 |
| `Y264_UNSAFE_NO_EMIT` | 0 | src/encoder/mbcode.c:6038 |
| `Y264_UNSAFE_NO_MBT` | 0 | src/encoder/encoder.c:10418 |
| `Y264_UNSAFE_NO_NAL` | 0 | src/encoder/encoder.c:3549 |
| `Y264_UNSAFE_NO_PREVPWAIT` | 0 | src/encoder/encoder.c:927 |
| `Y264_UNSAFE_NO_REFBWAIT` | 0 | src/encoder/encoder.c:911 |
| `Y264_VBV_ROWBRAKE_TRACE` | 0 | src/encoder/mbcode.c:6022 |
| `Y264_WEIGHTP_STAT` | 0 | src/encoder/encoder.c:951 |

## arm (16)

| knob | default | reader |
|---|---|---|
| `Y264_BAND_PRECOMP` | 0 | src/encoder/mbcode.c:6265 |
| `Y264_B_RECT` | 0 | src/encoder/mbcode.c:7995 |
| `Y264_HW` | off | src/encoder/encoder.c:18719 |
| `Y264_MAX_INPUT_MB` | ? | cli/yah264_cli.c:4131 |
| `Y264_MCSTF` | ? | src/encoder/mcstf.c:56 |
| `Y264_MCSTF_RANGE` | ? | src/encoder/mcstf.c:40 |
| `Y264_ME_HQ` | 0 | src/encoder/motion.c:211 |
| `Y264_NR_INTER` | 0 | src/encoder/encoder.c:2240 |
| `Y264_NR_INTRA` | 0 | src/encoder/encoder.c:2239 |
| `Y264_PROBE_TRELLIS` | 0 | src/encoder/mbcode.c:11223 |
| `Y264_P_PART_RD` | 0 | src/encoder/mbcode.c:12506 |
| `Y264_P_PART_RD_T` | 1 | src/encoder/mbcode.c:12513 |
| `Y264_QPSQ_MINW` | 0 | src/encoder/motion.c:218 |
| `Y264_STREAM_WINDOW` | ? | cli/yah264_cli.c:5190 |
| `Y264_SUB_FAR` | 0 | src/encoder/motion.c:213 |
| `Y264_TREL_SMOOTH` | on (0 = off) | src/encoder/mbcode.c:2238 |
