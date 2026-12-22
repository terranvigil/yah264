# The Y264_* knob census (generated -- edit scripts/knob_census.py OVERRIDES, not this file)

Regenerate: `python3 scripts/knob_census.py`. CI check: `--check`.

These are read only in a build configured with `-Ddev_knobs=true`. A default build reads just the ones the CLI sets to pass its own options down (src/common/env.h) and the CLI's two memory bounds, `Y264_MAX_INPUT_MB` and `Y264_STREAM_WINDOW`. Its CLI refuses to encode when any other is set.

The three tiers mean this:

- default: shipped behavior. The knob is its escape.
- instrument: measurement machinery. The [instruments catalog](instruments.md) lists one once it has produced a result.
- arm: a default-off gate still being priced. A refuted arm is removed. The local refused index records its verdict and the commit that removed it.

## default (67)

| knob | default | reader |
|---|---|---|
| `Y264_2PASS_MT` | 1 | cli/yah264_cli.c:8090 |
| `Y264_ABR_QCOMP` | 0.6 | src/encoder/rate.c:3686 |
| `Y264_ABR_TOL` | = param | src/encoder/encoder.c:5648 |
| `Y264_ABR_VBVOV` | 0.25 | src/encoder/rate.c:3707 |
| `Y264_AQ_D8` | 1 | src/encoder/mbcode.c:321 |
| `Y264_AQ_DARK` | 6.0 | src/encoder/mbcode.c:401 |
| `Y264_AQ_DARK_B0` | 0.08 | src/encoder/mbcode.c:402 |
| `Y264_AQ_DARK_B1` | 0.20 | src/encoder/mbcode.c:403 |
| `Y264_AQ_DARK_M` | 64 | src/encoder/mbcode.c:401 |
| `Y264_AQ_DARK_S0` | 0.35 | src/encoder/mbcode.c:403 |
| `Y264_AQ_DARK_S1` | 0.50 | src/encoder/mbcode.c:404 |
| `Y264_AQ_DARK_V` | 16 | src/encoder/mbcode.c:402 |
| `Y264_AQ_DC` | = rate mode: 1.3 uncapped CRF, 1.04 capped CRF or bitrate target | src/encoder/encoder.c:6514 |
| `Y264_AQ_FADE` | 0.2 (0 = off) | src/encoder/mbcode.c:404 |
| `Y264_AQ_FADE_N` | 6 | src/encoder/mbcode.c:405 |
| `Y264_AQ_MODE` | 2 | src/encoder/mbcode.c:289 |
| `Y264_B8_DIRECT` | 1 | src/encoder/mbcode.c:7782 |
| `Y264_B8_QGATE` | 10 | src/encoder/mbcode.c:7956 |
| `Y264_BAND_ROWS` | 2 | src/encoder/mbcode.c:6179 |
| `Y264_BSKIP_SCREEN` | 1 | src/encoder/encoder.c:5159 |
| `Y264_B_8X8` | 1 | src/encoder/mbcode.c:7773 |
| `Y264_B_SKIP_EXIT` | 1 | src/encoder/mbcode.c:4000 |
| `Y264_CDC_LAM` | 64 | src/encoder/mbcode.c:4309 |
| `Y264_CDC_RD` | 1 | src/encoder/mbcode.c:4315 |
| `Y264_CRF_CPLX` | 1 | src/encoder/rate.c:3677 |
| `Y264_CRF_LEVEL` | 2.3 | src/encoder/rate.c:729 |
| `Y264_DARK_IADMIT` | 12 | src/encoder/encoder.c:5195 |
| `Y264_DARK_SKIPLIFT` | 16 | src/encoder/encoder.c:5211 |
| `Y264_DARK_SKIPLIFT_P` | = Y264_DARK_SKIPLIFT / 2 | src/encoder/encoder.c:5214 |
| `Y264_DARK_SURV` | 1 | src/encoder/encoder.c:5196 |
| `Y264_DCTDEC` | 1 | src/encoder/mbcode.c:4798 |
| `Y264_DIRECT_AUTO` | -1 | src/encoder/encoder.c:578 |
| `Y264_DZ_INTER` | -1 | src/dsp/transform.c:847 |
| `Y264_DZ_INTRA` | -1 | src/dsp/transform.c:846 |
| `Y264_FAST_PSKIP` | 1 | src/encoder/mbcode.c:6076 |
| `Y264_FLAT_SKIP_DC` | 1 | src/encoder/mbcode.c:11849 |
| `Y264_GPQ_CONSUME` | 1 | src/encoder/encoder.c:9185 |
| `Y264_L3_SCHED` | 15 | src/common/threadpool.c:1357 |
| `Y264_MBT_BLEG_REUSE` | 1 | src/encoder/encoder.c:9175 |
| `Y264_MBT_BREF` | 1 | src/encoder/encoder.c:280 |
| `Y264_MBT_PAIR_SCALE` | 1 | src/encoder/encoder.c:8354 |
| `Y264_ME_AGREE` | 1 | src/encoder/motion.c:242 |
| `Y264_ME_MINW` | 1920 | src/encoder/motion.c:240 |
| `Y264_NTP_LEAD` | = the start-lead rule | src/common/threadpool.c:1441 |
| `Y264_NTP_PAIR` | -1 | src/common/threadpool.c:1443 |
| `Y264_PART_EARLYTERM` | 4 | src/encoder/mbcode.c:6115 |
| `Y264_PSY_DARK` | 5.0 | src/encoder/mbcode.c:935 |
| `Y264_P_INTRA_CABAC` | 1 | src/encoder/mbcode.c:12416 |
| `Y264_QPEL_SKIPQ` | 96 | src/encoder/motion.c:252 |
| `Y264_RCP_LAG` | 1 | src/encoder/encoder.c:501 |
| `Y264_RC_CARRY` | 1 | cli/yah264_cli.c:2198 |
| `Y264_SKIP_CLIFT` | 1 | src/encoder/mbcode.c:11628 |
| `Y264_STAIR_BDEPTH` | 1 | src/encoder/encoder.c:397 |
| `Y264_STAIR_TDIR` | 1 | src/encoder/encoder.c:633 |
| `Y264_STAIR_WIDE` | 1 | src/encoder/encoder.c:434 |
| `Y264_STQ` | -1 | src/encoder/encoder.c:916 |
| `Y264_TP_CPLXBLUR` | 20.0 | src/encoder/encoder.c:6140 |
| `Y264_TP_IPF` | 1.4 | src/encoder/encoder.c:6143 |
| `Y264_TP_PBF` | 1.3 | src/encoder/encoder.c:6144 |
| `Y264_TREL_SMOOTH_V` | 8 | src/encoder/mbcode.c:2224 |
| `Y264_UMH_RANGE` | 16 | src/encoder/motion.c:777 |
| `Y264_VBV_LOW` | 0.25 | src/encoder/rate.c:722 |
| `Y264_VBV_PLAN` | 1 | src/encoder/rate.c:720 |
| `Y264_VBV_POSTI` | 1.0 | src/encoder/rate.c:721 |
| `Y264_W2` | = pool present | src/encoder/encoder.c:6658 |
| `Y264_WF_CAPK` | -2 | src/encoder/encoder.c:4263 |
| `Y264_WP_FINE` | 1 | src/encoder/encoder.c:1408 |

## instrument (58)

| knob | default | reader |
|---|---|---|
| `Y264_ADME_LOG` | 0 | src/encoder/encoder.c:7447 |
| `Y264_ASM_OFF` | 0 | src/common/cpu.c:221 |
| `Y264_B8_STAT` | 0 | src/encoder/mbcode.c:7846 |
| `Y264_BLATE_STAT` | ? | src/encoder/encoder.c:6373 |
| `Y264_BPROF` | 0 | src/encoder/mbcode.c:8729 |
| `Y264_BPROF2` | 0 | src/encoder/mbcode.c:8155 |
| `Y264_CABAC_TRACE` | ? | src/encoder/cabac.c:51 |
| `Y264_DBG_SEEK_SKIP` | -1 | cli/yah264_cli.c:2840 |
| `Y264_DIAG_COLWATCH` | 0 | src/encoder/mbcode.c:38 |
| `Y264_DIAG_DIRECTOK` | 0 | src/encoder/mbcode.c:39 |
| `Y264_DIAG_NOHPEL` | 0 | src/encoder/motion.c:345 |
| `Y264_DIAG_TDIRLIM` | 0 | src/encoder/mbcode.c:37 |
| `Y264_DIRECT_LRVOTE` | 0 | src/encoder/encoder.c:8476 |
| `Y264_DIRECT_PERMB` | -1 | src/encoder/encoder.c:528 |
| `Y264_DIRECT_SCORE` | 0 | src/encoder/encoder.c:2639 |
| `Y264_DIRECT_WHY` | 0 | src/encoder/encoder.c:2621 |
| `Y264_EST_FROZEN` | 0 | src/encoder/mbcode.c:6018 |
| `Y264_EST_SCRTRACE` | 0 | src/encoder/mbcode.c:5042 |
| `Y264_EST_TWICE` | 0 | src/encoder/mbcode.c:5986 |
| `Y264_GOP_FORCE_G` | ? | cli/yah264_cli.c:4875 |
| `Y264_GOP_FORCE_K` | ? | cli/yah264_cli.c:4885 |
| `Y264_GOP_TRACE` | ? | cli/yah264_cli.c:5138 |
| `Y264_GPQ_WARMUP` | 24 | src/encoder/gpu.c:104 |
| `Y264_GPU_PHASEA` | 0 | src/encoder/gpu.c:44 |
| `Y264_HEX_ORACLE` | 0 | src/encoder/motion.c:751 |
| `Y264_L3_FAKE` | 0 | src/common/cpu.c:475 |
| `Y264_LA_BUF` | ? | src/encoder/encoder.c:953 |
| `Y264_LA_STAT` | ? | src/encoder/encoder.c:6753 |
| `Y264_LRSUB_CENSUS` | 0 | src/encoder/encoder.c:7747 |
| `Y264_LRSUB_PROBE` | 0 | src/encoder/encoder.c:7806 |
| `Y264_MBTREE_OFF` | = param | src/encoder/encoder.c:6282 |
| `Y264_MBTREE_STRENGTH` | = 5*(1-qcomp)*0.7, 1.4 at qcomp 0.6 (fallback path 2.0) | src/encoder/encoder.c:9300 |
| `Y264_MBT_DEPFLOOR` | = param | src/encoder/encoder.c:5224 |
| `Y264_MBT_MISSWHY` | 0 | src/encoder/encoder.c:9203 |
| `Y264_MBT_PLAY` | ? | src/encoder/encoder.c:10501 |
| `Y264_MBT_REC` | ? | src/encoder/encoder.c:10501 |
| `Y264_MBT_SPLIT` | 0 | src/encoder/encoder.c:9192 |
| `Y264_MEREUSE_TRACE` | 0 | src/encoder/mbcode.c:6588 |
| `Y264_ME_ETSTAT` | 0 | src/encoder/motion.c:301 |
| `Y264_NTP_PROF` | 0 | src/common/threadpool.c:68 |
| `Y264_PSY_FLAT_LOG` | 0 | src/encoder/encoder.c:7440 |
| `Y264_QP_TRACE` | 0 | src/encoder/encoder.c:3283 |
| `Y264_RC_PLAY` | ? | src/encoder/rcreplay.h:165 |
| `Y264_RC_PLAY_K` | 1.0 | src/encoder/rcreplay.h:185 |
| `Y264_RC_REC` | ? | src/encoder/rcreplay.h:165 |
| `Y264_SIMD_FORCE` | unset | src/common/cpu.c:216 |
| `Y264_SKIP_ORACLE` | ? | src/encoder/skiporacle.c:35 |
| `Y264_SKIP_ORACLE_AT` | pre | src/encoder/skiporacle.c:47 |
| `Y264_SKIP_ORACLE_SIDE` | ? | src/encoder/skiporacle.c:37 |
| `Y264_THREAD_PROF` | 0 | src/encoder/encoder.c:116 |
| `Y264_TYPE_ORACLE` | ? | src/encoder/encoder.c:10744 |
| `Y264_UNSAFE_NO_EMIT` | 0 | src/encoder/mbcode.c:5973 |
| `Y264_UNSAFE_NO_MBT` | 0 | src/encoder/encoder.c:10699 |
| `Y264_UNSAFE_NO_NAL` | 0 | src/encoder/encoder.c:3479 |
| `Y264_UNSAFE_NO_PREVPWAIT` | 0 | src/encoder/encoder.c:901 |
| `Y264_UNSAFE_NO_REFBWAIT` | 0 | src/encoder/encoder.c:885 |
| `Y264_VBV_ROWBRAKE_TRACE` | 0 | src/encoder/mbcode.c:5957 |
| `Y264_WEIGHTP_STAT` | 0 | src/encoder/encoder.c:925 |

## arm (16)

| knob | default | reader |
|---|---|---|
| `Y264_BAND_PRECOMP` | 0 | src/encoder/mbcode.c:6200 |
| `Y264_B_RECT` | 0 | src/encoder/mbcode.c:7929 |
| `Y264_HW` | off | src/encoder/encoder.c:18703 |
| `Y264_MAX_INPUT_MB` | ? | cli/yah264_cli.c:4122 |
| `Y264_MCSTF` | ? | src/encoder/mcstf.c:56 |
| `Y264_MCSTF_RANGE` | ? | src/encoder/mcstf.c:40 |
| `Y264_ME_HQ` | 0 | src/encoder/motion.c:241 |
| `Y264_NR_INTER` | 0 | src/encoder/encoder.c:2183 |
| `Y264_NR_INTRA` | 0 | src/encoder/encoder.c:2182 |
| `Y264_PROBE_TRELLIS` | 0 | src/encoder/mbcode.c:11121 |
| `Y264_P_PART_RD` | 0 | src/encoder/mbcode.c:12399 |
| `Y264_P_PART_RD_T` | 1 | src/encoder/mbcode.c:12406 |
| `Y264_QPSQ_MINW` | 0 | src/encoder/motion.c:248 |
| `Y264_STREAM_WINDOW` | ? | cli/yah264_cli.c:5181 |
| `Y264_SUB_FAR` | 0 | src/encoder/motion.c:243 |
| `Y264_TREL_SMOOTH` | on (0 = off) | src/encoder/mbcode.c:2224 |
