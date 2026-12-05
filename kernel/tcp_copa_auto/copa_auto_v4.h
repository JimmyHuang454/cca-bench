/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copa-Auto v4: Clean, strictly layered first-principles congestion control
 * (pure 64-bit integer C).
 *
 * Architecture (4 strictly decoupled modules, 2 phases: CRUISE + PROBE_EMPTY):
 *   1. k = c / mu estimation: Multi-scale detrended delivery-rate dispersion
 *      across 16-20 RTT-anchored bins with L=1/L=4 Richardson extrapolation
 *      k_hat = (4*k4 - k1)/3 (cancels ACK aggregation & periodic TDD noise).
 *   2. (R0, j) estimation: Unified passive low-flight observer + two-stage
 *      PROBE_EMPTY (Stage 1 gentle 0.90x confirmation -> Stage 2 0.75x drain).
 *      NEVER writes delta directly (except resetting on upward R0 shift).
 *   3. Outer loop (every 4 steady RTTs): Closed-form target d_{q,theta}* with
 *      observable queue floor W_floor(j) + dual-regime Prop. 9 AIMD on 1/delta
 *      (empty-queue 1.5x wakeup when W ~ 0 on jittery links).
 *   4. Inner loop (per ACK): Pure Copa target window + velocity + delay-only
 *      TCPCOOP competitive mode; default mode is 100% loss-insensitive.
 */
#ifndef COPA_AUTO_V4_H
#define COPA_AUTO_V4_H

#include "copa_auto_math.h"

#define COPA_V4_MIN_CWND_PKTS     4U
#define COPA_V4_MAX_CWND_PKTS     1000000U
#define COPA_V4_MAX_JITTER_US     20000ULL    /* 20 ms cap on jitter floor j */
#define COPA_V4_MIN_RTT_WIN_US    10000000ULL /* 10 s sliding min-RTT window */
#define COPA_V4_EMPTY_PERIOD_US   15000000ULL /* 15 s aligned PROBE_EMPTY slot */
#define COPA_V4_DELTA_MIN_Q20     1049U       /* 0.001 * 2^20 */
#define COPA_V4_DELTA_MAX_Q20     524288U     /* 0.50  * 2^20 */
#define COPA_V4_DELTA_INIT_Q20    524288U     /* 0.50  * 2^20 */
#define COPA_V4_MAX_STEP_Q16      (2LL * COPA_LN2_Q16) /* ln(4) in Q16 */
#define COPA_V4_RATE_RING_SZ      20U

enum copa_v4_phase {
    COPA_V4_PHASE_CRUISE      = 0,
    COPA_V4_PHASE_PROBE_EMPTY = 1,
};

enum copa_v4_dir {
    COPA_V4_DIR_NONE = 0,
    COPA_V4_DIR_UP   = 1,
    COPA_V4_DIR_DOWN = 2,
};

/* Kathleen Nichols 3-sample windowed min/max filter */
struct copa_v4_mm_sample {
    u64 t;
    u64 v;
};

struct copa_v4_minmax {
    struct copa_v4_mm_sample s[3];
    bool init;
};

static inline u64 copa_v4_mm_get(const struct copa_v4_minmax *m)
{
    return m->init ? m->s[0].v : 0ULL;
}

static inline void copa_v4_mm_reset(struct copa_v4_minmax *m, u64 t, u64 v)
{
    m->s[0].t = m->s[1].t = m->s[2].t = t;
    m->s[0].v = m->s[1].v = m->s[2].v = v;
    m->init = true;
}

static inline void copa_v4_mm_subwin(struct copa_v4_minmax *m, u64 win, u64 t, u64 v)
{
    u64 dt = (t >= m->s[0].t) ? (t - m->s[0].t) : 0ULL;

    if (dt > win) {
        m->s[0] = m->s[1];
        m->s[1] = m->s[2];
        m->s[2].t = t;
        m->s[2].v = v;
        if (t >= m->s[0].t && (t - m->s[0].t) > win) {
            m->s[0] = m->s[1];
            m->s[1] = m->s[2];
            m->s[2].t = t;
            m->s[2].v = v;
        }
    } else if (m->s[1].t == m->s[0].t && dt > win / 4ULL) {
        m->s[2].t = m->s[1].t = t;
        m->s[2].v = m->s[1].v = v;
    } else if (m->s[2].t == m->s[1].t && dt > win / 2ULL) {
        m->s[2].t = t;
        m->s[2].v = v;
    }
}

static inline u64 copa_v4_mm_min(struct copa_v4_minmax *m, u64 win, u64 t, u64 v)
{
    if (!m->init || v <= m->s[0].v || (t >= m->s[2].t && (t - m->s[2].t) > win)) {
        copa_v4_mm_reset(m, t, v);
        return v;
    }
    if (v <= m->s[1].v) {
        m->s[2].t = m->s[1].t = t;
        m->s[2].v = m->s[1].v = v;
    } else if (v <= m->s[2].v) {
        m->s[2].t = t;
        m->s[2].v = v;
    }
    copa_v4_mm_subwin(m, win, t, v);
    return m->s[0].v;
}

static inline u64 copa_v4_mm_max(struct copa_v4_minmax *m, u64 win, u64 t, u64 v)
{
    if (!m->init || v >= m->s[0].v || (t >= m->s[2].t && (t - m->s[2].t) > win)) {
        copa_v4_mm_reset(m, t, v);
        return v;
    }
    if (v >= m->s[1].v) {
        m->s[2].t = m->s[1].t = t;
        m->s[2].v = m->s[1].v = v;
    } else if (v >= m->s[2].v) {
        m->s[2].t = t;
        m->s[2].v = v;
    }
    copa_v4_mm_subwin(m, win, t, v);
    return m->s[0].v;
}

/* Lightweight cross-flow board to align periodic PROBE_EMPTY slots on same host */
struct copa_v4_board {
    u64 slot_req[4];
};

struct copa_v4_cfg {
    bool mode_switching;  /* true: allow delay-triggered TCPCOOP competitive mode */
    s32  jitter_us;       /* < 0: auto PROBE_EMPTY; >= 0: fixed j [us] */
    u32  theta_milli;     /* 500 = 0.50 power-optimal; [10, 995] */
    u32  init_delta_q20;  /* default 0.50 (524288) */
};

struct copa_v4_state {
    struct copa_v4_cfg    cfg;
    struct copa_v4_board *board;

    /* Core Copa state */
    u64 cwnd_q10;          /* packets in Q10 */
    u32 delta_q20;         /* active delta in Q20 */
    u32 delta_run_q20;     /* outer-loop adapted delta (0 until first update) */
    u32 velocity;
    u8  direction;
    u32 same_direction;
    u64 last_rec_time_us;
    u64 last_rec_cwnd_q10;
    bool slow_start;
    u64 ss_confirm_since_us;
    u32 ss_high_dq_acks;
    u64 ss_high_dq_since_us;
    u64 dec_round_start_us;
    u64 dec_round_floor_q10;

    /* RTT & flow state */
    struct copa_v4_minmax win_rtt_min;
    struct copa_v4_minmax recent_rtt_min;
    struct copa_v4_minmax rtt_standing;
    struct copa_v4_minmax rtt_max;
    struct copa_v4_minmax recent_cwnd_max;
    u64 base_rtt_us;       /* R0 [us] */
    u64 standing_us;
    u64 srtt_us;
    u64 dq_us;             /* standing_us - base_rtt_us */
    u64 last_time_us;
    u64 loaded_since_us;
    u64 last_loaded_ack_us;
    bool last_ack_app_limited;
    u64 bw_ewma_bps;
    u64 recent_deliv_bps;
    u64 peak_bdp_q10;
    u32 last_mss;

    /* Competitive mode (delay-triggered TCPCOOP only; never loss-triggered) */
    bool competitive;
    u64  last_nearly_empty_us;
    u64  last_comp_backoff_us;

    /* Estimated physical parameters (R0, j, k, dq*) */
    bool has_jitter;
    bool first_empty_done;
    u64  jitter_us;        /* j [us] */
    s64  log_k_q16;        /* smoothed ln(k_us) in Q16 */
    bool has_k;
    u64  k_us;             /* estimated k = c / mu [us] */
    u64  dq_target_us;     /* closed-form d_{q,theta}* [us] */
    u64  last_k1_us;       /* telemetry: scale L=1 dispersion */
    u64  last_k4_us;       /* telemetry: scale L=4 dispersion */

    /* Phase & two-stage PROBE_EMPTY state */
    u8   phase;
    u8   empty_stage;      /* 1: 0.90x light check, 2: 0.75x drain */
    bool empty_is_aligned;
    bool empty_is_anomaly;
    u64  phase_start_us;
    u64  phase_deadline_us;
    u64  saved_cwnd_q10;
    u64  saved_bw_bps;
    u64  empty_ref_bw_bps;
    u64  phase_pacing_bps;
    u64  empty_min_rtt_us;
    u64  empty_round_min_us;
    u64  empty_prev_round_min_us;
    u64  empty_round_start_us;
    u32  empty_rounds;
    u32  empty_flat_rounds;
    u64  empty_prev_cum_min_us;
    u32  empty_no_drop_rounds;
    u64  empty_first_round_min_us;
    u64  empty_sample_start_us;
    u64  empty_sample_until_us;
    u64  empty_stand_sum_us;
    u32  empty_stand_cnt;
    u64  last_empty_slot;
    bool has_empty_slot;
    u64  last_anomaly_probe_us;
    u8   anomaly_fail_streak;
    u64  base_shift_since_us;
    u64  passive_j_at_us;
    u64  j_jump_round_start_us;
    u64  j_jump_dq_sum_us;
    u32  j_jump_dq_cnt;
    u32  j_jump_rounds;

    /* Passive empty-pipe observer (app-limited / low-flight) */
    u64  low_win_start_us;
    u64  low_min_us;
    u32  low_samples;
    u64  low_dq_sum_us;
    u32  low_windows;
    u64  raised_min_us;
    u32  raised_windows;

    /* Multi-scale detrended delivery-rate dispersion (k estimator) */
    u64  rate_ring[COPA_V4_RATE_RING_SZ];
    u64  dt_ring[COPA_V4_RATE_RING_SZ];
    u32  rate_cnt;
    u32  rate_head;
    u64  rate_bin_start_us;
    u64  rate_bin_bytes;
    bool rate_bin_dirty;
    u64  rate_bin_min_dq_us;
    u64  rate_bin_min_cwnd_q10;
    u64  rate_bin_max_cwnd_q10;
    u64  rate_suppress_until_us;

    /* Outer 4-RTT update cycle */
    u64  cycle_round_start_us;
    u32  cycle_rounds;
    bool cycle_dirty;
    u64  cycle_dq_sum_us;
    u64  cycle_acks;
    u32  low_j_streak;
    u64  low_j_sum_us;
};

static inline bool copa_v4_fixed_j(const struct copa_v4_cfg *cfg)
{
    return cfg->jitter_us >= 0;
}

static inline u64 copa_v4_fixed_j_us(const struct copa_v4_cfg *cfg)
{
    return cfg->jitter_us > 0 ? min_t(u64, (u64)cfg->jitter_us, 100000ULL) : 0ULL;
}

static inline void copa_v4_reset_velocity(struct copa_v4_state *st)
{
    st->velocity = 1U;
    st->direction = COPA_V4_DIR_NONE;
    st->same_direction = 0U;
    st->last_rec_time_us = 0ULL;
}

static inline void copa_v4_reset_cycle(struct copa_v4_state *st, u64 now_us)
{
    st->cycle_round_start_us = now_us;
    st->cycle_rounds = 0U;
    st->cycle_dirty = false;
    st->cycle_dq_sum_us = 0ULL;
    st->cycle_acks = 0ULL;
}

static inline void copa_v4_reset_dispersion(struct copa_v4_state *st)
{
    st->rate_cnt = 0U;
    st->rate_head = 0U;
    st->rate_bin_start_us = 0ULL;
    st->rate_bin_bytes = 0ULL;
    st->rate_bin_dirty = false;
    st->rate_bin_min_dq_us = 0ULL;
    st->rate_bin_min_cwnd_q10 = 0ULL;
    st->rate_bin_max_cwnd_q10 = 0ULL;
    st->last_k1_us = 0ULL;
    st->last_k4_us = 0ULL;
}

static inline void copa_v4_init(struct copa_v4_state *st,
                                struct copa_v4_cfg cfg,
                                struct copa_v4_board *board,
                                u64 now_us,
                                u32 init_cwnd_pkts)
{
    u32 cwnd = max_t(u32, init_cwnd_pkts, COPA_V4_MIN_CWND_PKTS);

    __builtin_memset(st, 0, sizeof(*st));
    if (cfg.theta_milli < 10U || cfg.theta_milli > 995U)
        cfg.theta_milli = 500U;
    if (cfg.init_delta_q20 < COPA_V4_DELTA_MIN_Q20 ||
        cfg.init_delta_q20 > COPA_V4_DELTA_MAX_Q20)
        cfg.init_delta_q20 = COPA_V4_DELTA_INIT_Q20;

    st->cfg = cfg;
    st->board = board;
    st->cwnd_q10 = (u64)cwnd << 10;
    st->delta_q20 = cfg.init_delta_q20;
    st->velocity = 1U;
    st->slow_start = true;
    st->last_time_us = now_us;
    st->last_nearly_empty_us = now_us;
    st->last_mss = 1448U;
    st->phase = COPA_V4_PHASE_CRUISE;

    if (copa_v4_fixed_j(&cfg)) {
        st->has_jitter = true;
        st->first_empty_done = true;
        st->jitter_us = copa_v4_fixed_j_us(&cfg);
    }
    copa_v4_reset_cycle(st, now_us);
}

/* Unified base-RTT upward transition: resets stale R0-dependent state cleanly */
static inline void copa_v4_commit_base_rtt(struct copa_v4_state *st, u64 now_us, u64 new_base)
{
    st->base_rtt_us = new_base;
    copa_v4_mm_reset(&st->win_rtt_min, now_us, new_base);
    copa_v4_mm_reset(&st->recent_rtt_min, now_us, new_base);
    st->competitive = false;
    st->last_nearly_empty_us = now_us;
    st->base_shift_since_us = 0ULL;
    st->anomaly_fail_streak = 0U;
    st->k_us = 0ULL;
    st->has_k = false;
    st->log_k_q16 = 0LL;
    st->dq_target_us = 0ULL;
    st->delta_run_q20 = 0U;
    st->delta_q20 = st->cfg.init_delta_q20;
    copa_v4_reset_dispersion(st);
    copa_v4_reset_cycle(st, now_us);
}

/*
 * Module 1: Multi-scale detrended delivery-rate dispersion (Props. 1-3).
 * Computes k_hat = (4*k4 - k1)/3 from chronologically unwrapped rate_ring[0..n-1].
 */
static inline bool copa_v4_compute_dispersion_k(struct copa_v4_state *st, u64 *out_k_us)
{
    u32 n = st->rate_cnt;
    u64 r[COPA_V4_RATE_RING_SZ];
    s64 x[COPA_V4_RATE_RING_SZ];
    s64 e[COPA_V4_RATE_RING_SZ];
    u64 r_sum = 0ULL, dt_sum = 0ULL, r_mean, dt_mean_us;
    s64 x_sum = 0LL, x_bar, s_uu, s_ux = 0LL;
    u64 sum1 = 0ULL, sum4 = 0ULL;
    u64 cv2_1_q20, cv2_4_q20, k1_us, k4_us, k_est;
    u32 i, start, m;

    if (n < 10U || n > COPA_V4_RATE_RING_SZ) {
        *out_k_us = 0ULL;
        return false;
    }

    start = (st->rate_head + COPA_V4_RATE_RING_SZ - n) % COPA_V4_RATE_RING_SZ;
    for (i = 0; i < n; i++) {
        u32 idx = (start + i) % COPA_V4_RATE_RING_SZ;
        r[i] = st->rate_ring[idx];
        r_sum += r[i];
        dt_sum += st->dt_ring[idx];
    }

    r_mean = div64_u64(r_sum, (u64)n);
    dt_mean_us = div64_u64(dt_sum, (u64)n);
    if (r_mean == 0ULL || dt_mean_us == 0ULL) {
        *out_k_us = 0ULL;
        return false;
    }

    /* Normalize relative to r_mean in Q10 (clamped [0, 4096]) to avoid u64 overflow */
    for (i = 0; i < n; i++) {
        u64 x_q10 = min_t(u64, div64_u64(r[i] << 10, r_mean), 4096ULL);
        x[i] = (s64)x_q10;
        x_sum += x[i];
    }

    x_bar = div64_s64(x_sum, (s64)n);
    s_uu = div64_s64((s64)n * ((s64)n * (s64)n - 1LL), 3LL);
    for (i = 0; i < n; i++) {
        s64 u_i = 2LL * (s64)i - (s64)(n - 1U);
        s_ux += u_i * x[i];
    }

    for (i = 0; i < n; i++) {
        s64 u_i = 2LL * (s64)i - (s64)(n - 1U);
        s64 trend = div64_s64(s_ux * u_i, s_uu);
        e[i] = clamp_t(s64, x[i] - x_bar - trend, -2048LL, 2048LL);
        sum1 += (u64)(e[i] * e[i]);
    }

    cv2_1_q20 = div64_u64(sum1, (u64)(n - 2U));
    k1_us = (dt_mean_us * cv2_1_q20) >> 21;

    m = n - 3U;
    for (i = 0; i < m; i++) {
        s64 b4 = e[i] + e[i + 1U] + e[i + 2U] + e[i + 3U];
        sum4 += (u64)(b4 * b4);
    }
    cv2_4_q20 = div64_u64(sum4 * (u64)n, 16ULL * (u64)m * (u64)(n - 4U));
    k4_us = (dt_mean_us * cv2_4_q20) >> 19;
    if (cv2_4_q20 <= 2621ULL)
        k4_us = 0ULL;

    k_est = (4ULL * k4_us > k1_us) ? div64_u64(4ULL * k4_us - k1_us, 3ULL) : 0ULL;
    k_est = min_t(u64, k_est, 2ULL * k4_us);
    k_est = min_t(u64, k_est, 1000000ULL);

    st->last_k1_us = k1_us;
    st->last_k4_us = k4_us;
    *out_k_us = k_est;
    return true;
}

static inline void copa_v4_push_rate_bin(struct copa_v4_state *st, u64 rate_bps, u64 dt_us)
{
    st->rate_ring[st->rate_head] = rate_bps;
    st->dt_ring[st->rate_head] = dt_us;
    st->rate_head = (st->rate_head + 1U) % COPA_V4_RATE_RING_SZ;
    if (st->rate_cnt < COPA_V4_RATE_RING_SZ)
        st->rate_cnt++;
}

/* Smooth k_us in log domain (beta = 0.25); tiny k_sample decays geometrically to 0 */
static inline void copa_v4_smooth_k(struct copa_v4_state *st, u64 k_sample_us)
{
    if (k_sample_us < 15ULL) {
        if (!st->has_k || st->k_us <= 20ULL) {
            st->k_us = 0ULL;
            st->has_k = false;
            st->log_k_q16 = 0LL;
        } else {
            st->k_us = (st->k_us * 7ULL) / 10ULL;
            if (st->k_us <= 20ULL) {
                st->k_us = 0ULL;
                st->has_k = false;
                st->log_k_q16 = 0LL;
            } else {
                st->log_k_q16 = copa_ln_ratio_q16(st->k_us, 1ULL);
            }
        }
        return;
    }

    {
        u64 clamped = clamp_t(u64, k_sample_us, 15ULL, 1000000ULL);
        s64 lk = copa_ln_ratio_q16(clamped, 1ULL);
        if (!st->has_k) {
            st->log_k_q16 = lk;
            st->has_k = true;
        } else {
            st->log_k_q16 = div64_s64(3LL * st->log_k_q16 + lk, 4LL);
        }
        st->k_us = copa_exp_q16(st->log_k_q16) >> COPA_Q16_SHIFT;
        if (st->k_us < 15ULL)
            st->k_us = 15ULL;
    }
}

static inline u64 copa_v4_pacing_rate_bps(const struct copa_v4_state *st, u32 mss)
{
    u64 stand = st->standing_us;
    u64 cwnd_bytes = (st->cwnd_q10 * (u64)mss) >> 10;

    if (st->phase != COPA_V4_PHASE_CRUISE && st->phase_pacing_bps > 0)
        return st->phase_pacing_bps;
    if (stand == 0ULL)
        return 0ULL;
    return div64_u64(cwnd_bytes * 2000000ULL, stand);
}

/* Loss handler: default mode is 100% no-op except RTO persistent congestion */
static inline void copa_v4_on_loss(struct copa_v4_state *st, u64 now_us, bool persistent)
{
    if (persistent) {
        st->phase = COPA_V4_PHASE_CRUISE;
        st->phase_pacing_bps = 0ULL;
        st->competitive = false;
        st->last_nearly_empty_us = now_us;
        st->cwnd_q10 = (u64)COPA_V4_MIN_CWND_PKTS << 10;
        st->slow_start = true;
        st->ss_confirm_since_us = 0ULL;
        st->ss_high_dq_acks = 0U;
        st->ss_high_dq_since_us = 0ULL;
        st->loaded_since_us = 0ULL;
        st->peak_bdp_q10 = 0ULL;
        copa_v4_reset_velocity(st);
        copa_v4_reset_dispersion(st);
        copa_v4_reset_cycle(st, now_us);
        return;
    }

    if (!st->competitive)
        return;

    if (st->last_comp_backoff_us > 0ULL && now_us < st->last_comp_backoff_us + st->srtt_us)
        return;
    st->delta_q20 = min_t(u32, st->delta_q20 * 2U, COPA_V4_DELTA_MAX_Q20);
    st->last_comp_backoff_us = now_us;
}

/* Passive empty-pipe observer for low-flight / app-limited / post-idle ACKs */
static inline void copa_v4_observe_empty(struct copa_v4_state *st,
                                         u64 now_us,
                                         u64 rtt_us,
                                         bool low_flight)
{
    u64 base = st->base_rtt_us;
    u64 span;

    if (base == 0ULL)
        return;
    span = max_t(u64, base / 2ULL, 1000ULL);
    if (!low_flight || st->low_samples == 0U || now_us > st->low_win_start_us + 2ULL * span) {
        st->low_samples = 0U;
        st->low_win_start_us = now_us;
        st->low_min_us = rtt_us;
    }
    if (!low_flight)
        return;

    st->low_min_us = min_t(u64, st->low_min_us, rtt_us);
    st->low_samples++;
    if (st->low_samples < 2U || now_us < st->low_win_start_us + span)
        return;
    st->low_samples = 0U;

    if (st->low_min_us > base + st->jitter_us + max_t(u64, 5000ULL, base / 5ULL)) {
        st->raised_min_us = st->raised_windows ? min_t(u64, st->raised_min_us, st->low_min_us)
                                               : st->low_min_us;
        if (++st->raised_windows >= 3U) {
            st->raised_windows = 0U;
            copa_v4_commit_base_rtt(st, now_us, st->raised_min_us);
        }
        return;
    }

    st->raised_windows = 0U;
    if (copa_v4_fixed_j(&st->cfg))
        return;

    st->low_dq_sum_us += (st->low_min_us > base) ? (st->low_min_us - base) : 0ULL;
    if (++st->low_windows >= 3U) {
        u64 j = min_t(u64, div64_u64(st->low_dq_sum_us, (u64)st->low_windows), COPA_V4_MAX_JITTER_US);
        st->jitter_us = st->has_jitter ? (3ULL * st->jitter_us + j) / 4ULL : j;
        st->has_jitter = true;
        st->first_empty_done = true;
        st->low_j_streak = 0U;
        st->low_j_sum_us = 0ULL;
        st->passive_j_at_us = now_us;
        st->low_windows = 0U;
        st->low_dq_sum_us = 0ULL;
    }
}

/* Start two-stage PROBE_EMPTY (Prop. 4) */
static inline void copa_v4_start_probe_empty(struct copa_v4_state *st,
                                             u64 now_us,
                                             u32 mss,
                                             bool aligned,
                                             bool anomaly)
{
    u64 srtt = max_t(u64, st->srtt_us, 10000ULL);
    u64 base = st->base_rtt_us ? st->base_rtt_us : srtt;
    u64 cwnd_bytes = (st->cwnd_q10 * (u64)mss) >> 10;
    u64 cwnd_rate = div64_u64(cwnd_bytes * 1000000ULL, max_t(u64, st->standing_us, base));
    u64 tight_bw = st->bw_ewma_bps;
    u64 ref_bw, min_rate, dur;

    if (st->recent_deliv_bps > 0ULL && (tight_bw == 0ULL || st->recent_deliv_bps < tight_bw))
        tight_bw = st->recent_deliv_bps;
    ref_bw = (tight_bw > 0ULL) ? min_t(u64, tight_bw, (cwnd_rate * 3ULL) / 2ULL) : cwnd_rate;
    min_rate = div64_u64((u64)COPA_V4_MIN_CWND_PKTS * (u64)mss * 1000000ULL, srtt);

    st->phase = COPA_V4_PHASE_PROBE_EMPTY;
    st->empty_is_aligned = aligned;
    st->empty_is_anomaly = anomaly;
    st->phase_start_us = now_us;
    st->saved_cwnd_q10 = st->cwnd_q10;
    st->saved_bw_bps = st->bw_ewma_bps;
    st->empty_ref_bw_bps = ref_bw;

    if (anomaly || !st->first_empty_done) {
        u64 max_dur = anomaly ? clamp_t(u64, 4ULL * srtt, 700000ULL, 2000000ULL) : 700000ULL;
        dur = clamp_t(u64, 6ULL * srtt, 180000ULL, max_dur);
        st->empty_stage = 2U;
        st->phase_pacing_bps = max_t(u64, (ref_bw * 75ULL) / 100ULL, min_rate);
    } else {
        dur = clamp_t(u64, 6ULL * srtt, 180000ULL, 1200000ULL);
        st->empty_stage = 1U;
        st->phase_pacing_bps = max_t(u64, (ref_bw * 90ULL) / 100ULL, min_rate);
    }
    st->phase_deadline_us = now_us + dur;

    st->empty_min_rtt_us = 0ULL;
    st->empty_round_min_us = 0ULL;
    st->empty_prev_round_min_us = 0ULL;
    st->empty_round_start_us = now_us;
    st->empty_rounds = 0U;
    st->empty_flat_rounds = 0U;
    st->empty_prev_cum_min_us = 0ULL;
    st->empty_no_drop_rounds = 0U;
    st->empty_first_round_min_us = 0ULL;
    st->empty_sample_start_us = 0ULL;
    st->empty_sample_until_us = 0ULL;
    st->empty_stand_sum_us = 0ULL;
    st->empty_stand_cnt = 0U;
    st->cycle_dirty = true;
}

/* Packet serialization time using peak-anchored BW so cwnd=4 starvation does not inflate 3*pkt_us */
static inline u64 copa_v4_ref_pkt_us(const struct copa_v4_state *st, u32 mss)
{
    u64 bw_ref = st->bw_ewma_bps;
    if (st->peak_bdp_q10 > 0ULL && st->base_rtt_us > 0ULL && mss > 0U) {
        u64 peak_bytes = (st->peak_bdp_q10 * (u64)mss) >> 10;
        u64 peak_bw = div64_u64(peak_bytes * 1000000ULL, st->base_rtt_us);
        if (peak_bw / 4ULL > bw_ref)
            bw_ref = peak_bw / 4ULL;
    }
    if (bw_ref == 0ULL || mss == 0U)
        return 0ULL;
    return div64_u64((u64)mss * 1000000ULL, bw_ref);
}

static inline void copa_v4_finish_probe_empty(struct copa_v4_state *st, u64 now_us)
{
    u64 base = st->base_rtt_us;
    u64 win_min_us = copa_v4_mm_get(&st->win_rtt_min);
    bool queue_growing = (st->empty_stage == 2U) &&
                         (st->saved_cwnd_q10 > (8ULL << 10)) &&
                         (base > 0ULL) &&
                         (st->empty_min_rtt_us > base + max_t(u64, 5000ULL, base / 10ULL)) &&
                         (st->empty_first_round_min_us > 0ULL) &&
                         (st->empty_prev_round_min_us >
                          st->empty_first_round_min_us +
                              max_t(u64, 5000ULL, st->empty_first_round_min_us / 6ULL));
    bool drained_ok = !queue_growing;
    bool base_rose = false;
    bool j_lifted = false;

    /* Strict invariant: Stage 1 (0.90x) MUST NOT lift R0 */
    if (drained_ok && st->empty_stage == 2U && base > 0ULL) {
        u64 shift_thresh = max_t(u64, 5000ULL, (base * 15ULL) / 100ULL);
        u64 pkt_us = copa_v4_ref_pkt_us(st, st->last_mss);
        u64 rose_thresh = max_t(u64, shift_thresh, 3ULL * pkt_us);
        bool flat_rose = (st->empty_flat_rounds >= 2U) &&
                         (st->empty_min_rtt_us > base + rose_thresh);
        bool win_expired_rose = st->empty_is_anomaly &&
                                (win_min_us > base + rose_thresh) &&
                                (st->empty_min_rtt_us > base + rose_thresh);
        u64 stuck_thresh = max_t(u64, max_t(u64, 10000ULL, base / 4ULL), 3ULL * pkt_us);
        bool stuck_rose = (st->empty_no_drop_rounds >= 2U) &&
                          (st->saved_cwnd_q10 <= (6ULL << 10)) &&
                          (st->empty_min_rtt_us > base + stuck_thresh);
        base_rose = flat_rose || win_expired_rose || stuck_rose;
        if (base_rose) {
            u64 lifted = (!flat_rose && !stuck_rose && win_expired_rose)
                             ? min_t(u64, win_min_us, st->empty_min_rtt_us)
                             : st->empty_min_rtt_us;
            copa_v4_commit_base_rtt(st, now_us, lifted);
        }
    }

    bool handover_unsettled = false;

    if (!base_rose && st->empty_min_rtt_us > 0ULL && st->empty_min_rtt_us < base)
        st->base_rtt_us = st->empty_min_rtt_us;

    if (base_rose && (st->empty_prev_round_min_us > st->base_rtt_us + 5000ULL)) {
        handover_unsettled = true;
        if (!copa_v4_fixed_j(&st->cfg)) {
            st->jitter_us = 0ULL;
            st->has_jitter = false;
            st->first_empty_done = false;
        }
    }

    if (drained_ok && !handover_unsettled && !copa_v4_fixed_j(&st->cfg) && st->empty_stand_cnt >= 2U) {
        u64 cur_base = st->base_rtt_us;
        u64 old_j = st->jitter_us;
        u64 mean_stand = div64_u64(st->empty_stand_sum_us, (u64)st->empty_stand_cnt);
        u64 pace_gap_us = (st->phase_pacing_bps > 0ULL && st->last_mss > 0U)
                              ? min_t(u64,
                                      div64_u64((u64)st->last_mss * 1000000ULL,
                                                st->phase_pacing_bps),
                                      40000ULL)
                              : 0ULL;
        u64 empty_floor_excess = (st->empty_min_rtt_us > cur_base)
                                     ? (st->empty_min_rtt_us - cur_base)
                                     : 0ULL;
        u64 delack_bias_us = min_t(u64, pace_gap_us, empty_floor_excess);
        u64 raw_j = (mean_stand > cur_base) ? (mean_stand - cur_base) : 0ULL;
        u64 measured_j = (raw_j > delack_bias_us) ? (raw_j - delack_bias_us) : 0ULL;
        measured_j = min_t(u64, measured_j, COPA_V4_MAX_JITTER_US);

        if (!st->has_jitter || !st->first_empty_done)
            st->jitter_us = measured_j;
        else if (st->empty_is_anomaly)
            st->jitter_us = (measured_j > st->jitter_us + 1500ULL)
                                ? measured_j
                                : (st->jitter_us + 3ULL * measured_j) / 4ULL;
        else if (measured_j <= 500ULL && st->jitter_us >= 1500ULL)
            st->jitter_us = measured_j;
        else if (st->empty_stage == 1U && measured_j < st->jitter_us)
            st->jitter_us = (3ULL * st->jitter_us + measured_j) / 4ULL;
        else
            st->jitter_us = (st->jitter_us + measured_j) / 2ULL;

        if (st->jitter_us > old_j + 1500ULL)
            j_lifted = true;
        st->has_jitter = true;
        st->low_j_streak = 0U;
        st->low_j_sum_us = 0ULL;
    }

    if (j_lifted || base_rose)
        st->anomaly_fail_streak = 0U;
    else if (!base_rose && st->empty_is_anomaly && st->anomaly_fail_streak < 4U)
        st->anomaly_fail_streak++;

    if (copa_v4_fixed_j(&st->cfg) || st->has_jitter)
        st->first_empty_done = true;

    /* Restore cwnd smoothly (capped near pre-drain BDP); NEVER touch delta here */
    {
        u64 restore_q10 = st->saved_cwnd_q10;
        u64 ref_bw = max_t(u64, st->saved_bw_bps, st->bw_ewma_bps);
        if (ref_bw > 0ULL && st->last_mss > 0U && st->base_rtt_us > 0ULL) {
            u64 target_rtt = st->base_rtt_us +
                             max_t(u64, st->dq_target_us, st->jitter_us + 2000ULL);
            u64 bdp_bytes = div64_u64(ref_bw * target_rtt, 1000000ULL);
            u64 bdp_q10 = div64_u64(bdp_bytes << 10, (u64)st->last_mss);
            u64 cap_q10 = (bdp_q10 * 105ULL) / 100ULL + (2ULL << 10);
            if (cap_q10 < restore_q10)
                restore_q10 = cap_q10;
        }
        st->cwnd_q10 = max_t(u64, restore_q10, (u64)COPA_V4_MIN_CWND_PKTS << 10);
    }

    st->phase = COPA_V4_PHASE_CRUISE;
    st->empty_stage = 0U;
    st->phase_pacing_bps = 0ULL;
    st->last_nearly_empty_us = now_us;
    st->rate_suppress_until_us = now_us + max_t(u64, 2ULL * st->srtt_us, 40000ULL);
    copa_v4_reset_dispersion(st);
    copa_v4_reset_velocity(st);
    copa_v4_reset_cycle(st, now_us);
}

/*
 * Module 3: Outer-loop update (every 4 steady RTTs in CRUISE).
 * Consumes (R0, j, k) -> closed-form target d_{q,theta}* -> Prop. 9 AIMD on 1/delta.
 */
static inline void copa_v4_outer_update(struct copa_v4_state *st, u32 mss)
{
    u64 base_rtt = st->base_rtt_us;
    u64 j = st->jitter_us;
    u64 cycle_dq_us, cycle_w_us, pkt_us = 0ULL;
    u64 k_sample_us = 0ULL;
    u64 dd1_floor, w_opt, w_floor, target_us;

    if (st->cycle_acks == 0ULL || base_rtt == 0ULL)
        return;

    cycle_dq_us = div64_u64(st->cycle_dq_sum_us, st->cycle_acks);

    /* Downward-j invariant: 4 consecutive cycles well below j -> adjust j down */
    if (!copa_v4_fixed_j(&st->cfg) && st->has_jitter && st->jitter_us > 0ULL) {
        if (cycle_dq_us * 100ULL < st->jitter_us * 70ULL) {
            st->low_j_sum_us += cycle_dq_us;
            if (++st->low_j_streak >= 4U) {
                u64 mean_low = div64_u64(st->low_j_sum_us, (u64)st->low_j_streak);
                st->jitter_us = (st->jitter_us + mean_low) / 2ULL;
                j = st->jitter_us;
                st->low_j_streak = 0U;
                st->low_j_sum_us = 0ULL;
            }
        } else {
            st->low_j_streak = 0U;
            st->low_j_sum_us = 0ULL;
        }
    }

    cycle_w_us = (cycle_dq_us > j) ? (cycle_dq_us - j) : 0ULL;
    if (st->bw_ewma_bps > 0ULL && mss > 0U)
        pkt_us = div64_u64((u64)mss * 1000000ULL, st->bw_ewma_bps);
    dd1_floor = max_t(u64, 500ULL, 2ULL * pkt_us);

    if (copa_v4_compute_dispersion_k(st, &k_sample_us)) {
        /* 2-packet D/D/1 quantization floor: suppress spurious tiny k on smooth wired links */
        if (pkt_us > 0ULL && k_sample_us > 0ULL) {
            u64 q_est = int_sqrt64(k_sample_us * (base_rtt + j));
            if (q_est <= 2ULL * pkt_us)
                k_sample_us = 0ULL;
        }
        copa_v4_smooth_k(st, k_sample_us);
    }

    /* Closed-form target + Prop. 5 observable floor on jittery links */
    w_opt = (st->has_k && st->k_us > 0ULL)
                ? copa_target_dq_us(0ULL, st->k_us, base_rtt + j, st->cfg.theta_milli)
                : 0ULL;
    w_floor = (j >= 1000ULL) ? max_t(u64, 1500ULL, j / 4ULL) : 0ULL;
    target_us = j + max_t(u64, w_opt, w_floor);
    st->dq_target_us = target_us;

    /* Clean D/D/1 wired link: return delta gently toward 0.50 */
    if (j < 1000ULL && target_us <= j + dd1_floor &&
        (target_us == 0ULL || cycle_dq_us <= j + dd1_floor)) {
        u32 cur = st->delta_run_q20 ? st->delta_run_q20 : st->delta_q20;
        u32 next = min_t(u32, (cur * 5U) / 4U, COPA_V4_DELTA_MAX_Q20);
        st->delta_run_q20 = next;
        st->delta_q20 = next;
        return;
    }

    /* Prop. 6 dual-regime AIMD outer loop on 1/delta */
    if (target_us > 0ULL) {
        u64 eff_dq = max_t(u64, cycle_dq_us, 10ULL);
        u32 cur_d = st->delta_run_q20 ? st->delta_run_q20 : st->delta_q20;
        u32 next_d;

        if (eff_dq >= target_us) {
            s64 err_q16 = clamp_t(s64, copa_ln_ratio_q16(eff_dq, target_us),
                                  0LL, COPA_V4_MAX_STEP_Q16);
            u64 mult_q16 = copa_exp_q16(err_q16 >> 2); /* eta = 0.25 */
            u64 nd = ((u64)cur_d * mult_q16) >> COPA_Q16_SHIFT;
            next_d = clamp_t(u32, (u32)min_t(u64, nd, (u64)COPA_V4_DELTA_MAX_Q20),
                             COPA_V4_DELTA_MIN_Q20, COPA_V4_DELTA_MAX_Q20);
        } else {
            s64 err_q16 = clamp_t(s64, copa_ln_ratio_q16(target_us, eff_dq),
                                  0LL, COPA_V4_MAX_STEP_Q16);
            u64 inv_cur_q16 = div64_u64(1ULL << 36, max_t(u32, cur_d, 1U));
            u64 inv_cap_q16 = (inv_cur_q16 * 3ULL) / 2ULL; /* max 1.5x per 4-RTT cycle */
            u64 inv_next_q16;
            if (j >= 1000ULL && cycle_w_us <= max_t(u64, 500ULL, pkt_us)) {
                inv_next_q16 = inv_cap_q16; /* beta_wake = 1.5 */
            } else {
                inv_next_q16 = inv_cur_q16 + 10ULL * (u64)err_q16; /* a = 10 pkts */
                if (inv_next_q16 > inv_cap_q16)
                    inv_next_q16 = inv_cap_q16;
            }
            next_d = (u32)div64_u64(1ULL << 36, max_t(u64, inv_next_q16, 1ULL));
            next_d = clamp_t(u32, next_d, COPA_V4_DELTA_MIN_Q20, COPA_V4_DELTA_MAX_Q20);
        }
        st->delta_run_q20 = next_d;
        st->delta_q20 = next_d;
    }
}

/* Optional delay-only competitive mode check (TCPCOOP; zero loss triggers) */
static inline void copa_v4_update_mode(struct copa_v4_state *st, u64 now_us, u64 recent_min_us)
{
    u64 rtt_max_us = copa_v4_mm_get(&st->rtt_max);
    u64 base = st->base_rtt_us;
    u64 span_us = (rtt_max_us > base) ? (rtt_max_us - base) : 0ULL;
    u64 dq_us = st->dq_us;
    u64 shift_thresh = max_t(u64, 5000ULL, (base * 15ULL) / 100ULL);
    bool floor_shifted = (base > 0ULL) &&
                         (recent_min_us > base + max_t(u64, shift_thresh, 10000ULL)) &&
                         (st->last_anomaly_probe_us == 0ULL ||
                          now_us >= st->last_anomaly_probe_us + 4000000ULL);
    bool nearly_empty;

    if (!st->cfg.mode_switching)
        return;

    if (st->phase == COPA_V4_PHASE_PROBE_EMPTY || floor_shifted) {
        st->last_nearly_empty_us = now_us;
        return;
    }

    if (st->has_jitter && st->jitter_us < 15000ULL) {
        u64 eff_dq = (dq_us > st->jitter_us) ? (dq_us - st->jitter_us) : 0ULL;
        u64 eff_span = (span_us > st->jitter_us) ? (span_us - st->jitter_us) : 0ULL;
        nearly_empty = (eff_dq <= 1000ULL) || (eff_dq <= eff_span / 2ULL + 100ULL);
    } else {
        nearly_empty = (dq_us == 0ULL) || (dq_us <= span_us / 2ULL + 100ULL);
    }
    if (!st->competitive) {
        u64 quiet_ceil = max_t(u64, 2ULL * st->dq_target_us, st->jitter_us + 15000ULL);
        if (st->last_ack_app_limited || dq_us <= quiet_ceil)
            nearly_empty = true;
    }

    if (nearly_empty)
        st->last_nearly_empty_us = now_us;

    {
        bool want_comp = (now_us > st->last_nearly_empty_us) &&
                         ((now_us - st->last_nearly_empty_us) > 10ULL * st->srtt_us);
        if (want_comp != st->competitive) {
            st->competitive = want_comp;
            if (want_comp) {
                st->phase = COPA_V4_PHASE_CRUISE;
                st->empty_stage = 0U;
                st->phase_pacing_bps = 0ULL;
                st->delta_q20 = clamp_t(u32, st->delta_q20, 20972U, COPA_V4_DELTA_MAX_Q20);
                st->last_comp_backoff_us = 0ULL;
            } else {
                st->delta_q20 = st->delta_run_q20 ? st->delta_run_q20 : st->cfg.init_delta_q20;
            }
        }
    }
}

/*
 * Main per-ACK congestion control step.
 * Returns updated congestion window in packets.
 */
static inline u32 copa_v4_on_ack(struct copa_v4_state *st,
                                 u64 now_us,
                                 u64 rtt_sample_us,
                                 u64 srtt_us,
                                 u32 acked_pkts,
                                 u32 mss,
                                 u64 rate_bps,
                                 bool app_limited,
                                 bool low_flight)
{
    u64 prev_time = st->last_time_us;
    u64 win_rtt_min_us, recent_min_us, standing_us, dq_us, srtt_eff;
    bool increase;

    if (now_us > st->last_time_us)
        st->last_time_us = now_us;
    if (mss > 0U)
        st->last_mss = mss;
    if (rtt_sample_us == 0ULL)
        return (u32)(st->cwnd_q10 >> 10);
    if (srtt_us == 0ULL)
        srtt_us = rtt_sample_us;
    st->srtt_us = srtt_us;
    srtt_eff = max_t(u64, srtt_us, 10000ULL);

    /* Track base RTT R0 (immediate downward update) */
    if (st->base_rtt_us == 0ULL || rtt_sample_us < st->base_rtt_us) {
        if (st->base_rtt_us > 0ULL && rtt_sample_us + 3000ULL < st->base_rtt_us)
            st->last_anomaly_probe_us = 0ULL;
        st->base_rtt_us = rtt_sample_us;
    }

    /* Application-idle pause handling */
    if (prev_time > 0ULL && now_us > prev_time &&
        (now_us - prev_time) >= max_t(u64, 4ULL * srtt_eff, 300000ULL)) {
        u64 gap_us = now_us - prev_time;

        st->phase = COPA_V4_PHASE_CRUISE;
        st->empty_stage = 0U;
        st->phase_pacing_bps = 0ULL;
        st->loaded_since_us = 0ULL;
        st->competitive = false;
        st->last_nearly_empty_us = now_us;
        copa_v4_reset_dispersion(st);
        if (st->last_ack_app_limited) {
            u64 decayed = st->peak_bdp_q10;
            if (gap_us > 1000000ULL)
                decayed = (decayed * 7ULL) / 10ULL;
            if (gap_us > 2000000ULL)
                decayed = (decayed * 7ULL) / 10ULL;
            st->peak_bdp_q10 = decayed;
            if (decayed / 2ULL > st->cwnd_q10)
                st->cwnd_q10 = min_t(u64, max_t(u64, 10ULL << 10, decayed / 2ULL),
                                     (u64)COPA_V4_MAX_CWND_PKTS << 10);
            if (decayed == 0ULL || st->cwnd_q10 < (decayed * 3ULL) / 4ULL) {
                st->slow_start = true;
                st->ss_confirm_since_us = 0ULL;
                st->ss_high_dq_acks = 0U;
                st->ss_high_dq_since_us = 0ULL;
            }
            copa_v4_reset_velocity(st);
        }
        copa_v4_reset_cycle(st, now_us);
    }

    /* Track loaded intervals vs app-limited intervals */
    if (srtt_us > 4ULL * rtt_sample_us ||
        (st->last_loaded_ack_us > 0ULL &&
         now_us > st->last_loaded_ack_us + max_t(u64, 2ULL * srtt_eff, 50000ULL))) {
        st->loaded_since_us = 0ULL;
    }
    if (!app_limited && srtt_us <= 4ULL * rtt_sample_us) {
        st->last_loaded_ack_us = now_us;
        if (st->loaded_since_us == 0ULL)
            st->loaded_since_us = now_us;
    }
    st->last_ack_app_limited = app_limited;

    /* Passive empty-pipe observer (merges RPC/low-flight and post-idle checks) */
    copa_v4_observe_empty(st, now_us, rtt_sample_us,
                          low_flight && st->phase == COPA_V4_PHASE_CRUISE &&
                              !st->competitive && srtt_us <= 4ULL * rtt_sample_us);

    /* Update RTT filters */
    win_rtt_min_us = copa_v4_mm_min(&st->win_rtt_min, COPA_V4_MIN_RTT_WIN_US, now_us, rtt_sample_us);
    recent_min_us = copa_v4_mm_min(&st->recent_rtt_min,
                                   clamp_t(u64, 8ULL * srtt_eff, 600000ULL, 2000000ULL),
                                   now_us, rtt_sample_us);
    standing_us = copa_v4_mm_min(&st->rtt_standing, max_t(u64, srtt_us / 2ULL, 1000ULL),
                                 now_us, rtt_sample_us);
    copa_v4_mm_max(&st->rtt_max, max_t(u64, 4ULL * srtt_us, 40000ULL), now_us, rtt_sample_us);
    st->standing_us = standing_us;
    dq_us = (standing_us > st->base_rtt_us) ? (standing_us - st->base_rtt_us) : 0ULL;
    st->dq_us = dq_us;

    /* Delivery-rate tracking */
    if (rate_bps > 0ULL) {
        if (!app_limited || rate_bps > st->recent_deliv_bps)
            st->recent_deliv_bps = st->recent_deliv_bps ? (st->recent_deliv_bps + rate_bps) / 2ULL
                                                        : rate_bps;
        if (!app_limited || rate_bps > st->bw_ewma_bps) {
            st->bw_ewma_bps = st->bw_ewma_bps ? (7ULL * st->bw_ewma_bps + rate_bps) / 8ULL
                                              : rate_bps;
            if (mss > 0U) {
                u64 bdp_q10 = div64_u64(
                    div64_u64(st->bw_ewma_bps * st->base_rtt_us, 1000000ULL) << 10, (u64)mss);
                if (bdp_q10 > st->peak_bdp_q10)
                    st->peak_bdp_q10 = bdp_q10;
            }
        }
    }

    /* Optional delay-only competitive mode */
    copa_v4_update_mode(st, now_us, recent_min_us);

    /* ==================== PHASE: PROBE_EMPTY (two-stage) ==================== */
    if (st->phase == COPA_V4_PHASE_PROBE_EMPTY) {
        u64 elapsed = (now_us > st->phase_start_us) ? (now_us - st->phase_start_us) : 0ULL;
        u64 base = st->base_rtt_us;
        bool finished = false;

        if (!app_limited && rate_bps > 0ULL && elapsed >= srtt_eff / 2ULL &&
            st->recent_deliv_bps > 0ULL &&
            st->recent_deliv_bps < (st->phase_pacing_bps * 85ULL) / 100ULL &&
            st->recent_deliv_bps < st->empty_ref_bw_bps) {
            u64 min_rate = div64_u64(
                (u64)COPA_V4_MIN_CWND_PKTS * (u64)mss * 1000000ULL, srtt_eff);
            u64 pct = (st->empty_stage == 2U) ? 75ULL : 90ULL;
            st->empty_ref_bw_bps = st->recent_deliv_bps;
            st->phase_pacing_bps = max_t(u64, (st->empty_ref_bw_bps * pct) / 100ULL, min_rate);
        }

        if (st->empty_min_rtt_us == 0ULL || rtt_sample_us < st->empty_min_rtt_us)
            st->empty_min_rtt_us = rtt_sample_us;
        if (st->empty_round_min_us == 0ULL || rtt_sample_us < st->empty_round_min_us)
            st->empty_round_min_us = rtt_sample_us;

        if (now_us >= st->empty_round_start_us + srtt_eff) {
            if (st->empty_round_min_us > 0ULL) {
                st->empty_rounds++;
                if (st->empty_first_round_min_us == 0ULL)
                    st->empty_first_round_min_us = st->empty_round_min_us;
                if (st->empty_prev_cum_min_us > 0ULL) {
                    u64 ctol = max_t(u64, 1000ULL, st->empty_min_rtt_us / 40ULL);
                    if (st->empty_min_rtt_us + ctol >= st->empty_prev_cum_min_us)
                        st->empty_no_drop_rounds++;
                    else
                        st->empty_no_drop_rounds = 0U;
                }
                st->empty_prev_cum_min_us = st->empty_min_rtt_us;

                if (st->empty_stage == 2U && st->empty_prev_round_min_us > 0ULL) {
                    u64 diff = (st->empty_prev_round_min_us > st->empty_round_min_us)
                                   ? (st->empty_prev_round_min_us - st->empty_round_min_us)
                                   : (st->empty_round_min_us - st->empty_prev_round_min_us);
                    u64 tol = max_t(u64, 1500ULL, st->empty_round_min_us / 25ULL);
                    if (diff <= tol)
                        st->empty_flat_rounds++;
                    else
                        st->empty_flat_rounds = 0U;
                }

                if (st->empty_stage == 1U && st->empty_rounds == 2U &&
                    st->empty_prev_round_min_us > 0ULL) {
                    u64 tau_drop = max_t(u64, 1000ULL, base / 20ULL);
                    u64 tau_base = max_t(u64, 1500ULL, base / 20ULL);
                    bool no_drop = (st->empty_prev_round_min_us <= st->empty_round_min_us + tau_drop);
                    bool at_base = (standing_us <= base + st->jitter_us + tau_base);

                    if (no_drop && at_base) {
                        if (copa_v4_fixed_j(&st->cfg)) {
                            copa_v4_finish_probe_empty(st, now_us);
                            finished = true;
                        } else {
                            u64 slen = clamp_t(u64, 3ULL * srtt_eff, 100000ULL, 250000ULL);
                            st->empty_sample_start_us = now_us;
                            st->empty_sample_until_us = now_us + slen;
                            st->phase_deadline_us = max_t(u64, st->phase_deadline_us,
                                                          st->empty_sample_until_us);
                        }
                    } else {
                        /* Escalate Stage 1 (0.90x) -> Stage 2 (0.75x drain) */
                        u64 min_rate = div64_u64(
                            (u64)COPA_V4_MIN_CWND_PKTS * (u64)mss * 1000000ULL, srtt_eff);
                        u64 ext = clamp_t(u64, 4ULL * srtt_eff, 250000ULL, 700000ULL);
                        st->empty_stage = 2U;
                        st->phase_pacing_bps = max_t(u64, (st->empty_ref_bw_bps * 75ULL) / 100ULL,
                                                     min_rate);
                        st->phase_deadline_us = max_t(u64, st->phase_deadline_us, now_us + ext);
                        st->empty_flat_rounds = 0U;
                        st->empty_no_drop_rounds = 0U;
                        st->empty_first_round_min_us = 0ULL;
                        st->empty_sample_start_us = 0ULL;
                        st->empty_sample_until_us = 0ULL;
                    }
                }

                st->empty_prev_round_min_us = st->empty_round_min_us;
                st->empty_round_min_us = 0ULL;
            }
            st->empty_round_start_us = now_us;
        }

        if (!finished && st->empty_stage == 2U && st->empty_sample_start_us == 0ULL &&
            elapsed >= max_t(u64, srtt_eff, 25000ULL)) {
            u64 tol = max_t(u64, 1000ULL, base / 20ULL);
            u64 samp_len = clamp_t(u64, 4ULL * srtt_eff, 120000ULL, 300000ULL);
            u64 tail_guard = clamp_t(u64, 2ULL * srtt_eff, 80000ULL, 200000ULL);
            bool back = standing_us <= base + st->jitter_us + tol;
            bool hit_r0 = (elapsed >= 2ULL * srtt_eff) &&
                          (st->empty_min_rtt_us > 0ULL) &&
                          (st->empty_min_rtt_us <= base + tol) &&
                          (st->empty_no_drop_rounds >= 1U);
            bool plat = (elapsed >= 2ULL * srtt_eff) &&
                        ((st->empty_flat_rounds >= 2U) || (st->empty_no_drop_rounds >= 2U));
            bool near_deadline = (now_us + tail_guard >= st->phase_deadline_us) &&
                                 (st->empty_prev_round_min_us == 0ULL ||
                                  st->empty_round_min_us == 0ULL ||
                                  st->empty_round_min_us + tol >= st->empty_prev_round_min_us);
            if (back || hit_r0 || plat || near_deadline) {
                st->empty_sample_start_us = now_us;
                st->empty_sample_until_us = min_t(u64, now_us + samp_len, st->phase_deadline_us);
            }
        }

        if (!finished && st->empty_sample_start_us > 0ULL) {
            st->empty_stand_sum_us += standing_us;
            st->empty_stand_cnt++;
        }

        if (!finished) {
            if (now_us >= st->phase_deadline_us ||
                (st->empty_sample_until_us > 0ULL && now_us >= st->empty_sample_until_us)) {
                copa_v4_finish_probe_empty(st, now_us);
            } else {
                if (st->empty_stage == 2U) {
                    u64 target_q10 = max_t(u64, (st->saved_cwnd_q10 * 70ULL) / 100ULL,
                                           (u64)COPA_V4_MIN_CWND_PKTS << 10);
                    u64 frac = min_t(u64, div64_u64(elapsed * 1024ULL, srtt_eff), 1024ULL);
                    st->cwnd_q10 = ((st->saved_cwnd_q10 * (1024ULL - frac)) +
                                    (target_q10 * frac)) >> 10;
                    st->cwnd_q10 = max_t(u64, st->cwnd_q10, (u64)COPA_V4_MIN_CWND_PKTS << 10);
                }
                return (u32)(st->cwnd_q10 >> 10);
            }
        }
    }

    /* Track 4-s sliding max cwnd for unified anomaly trigger */
    copa_v4_mm_max(&st->recent_cwnd_max, 4000000ULL, now_us, st->cwnd_q10);

    /* (T3) Unified anomaly trigger: floor-shifted R0 OR shrunk-cwnd with elevated dq */
    if (!low_flight && !st->slow_start && st->base_rtt_us > 0ULL) {
        u64 shift_thresh = max_t(u64, 5000ULL, (st->base_rtt_us * 15ULL) / 100ULL);
        u64 ho_pkt_us = copa_v4_ref_pkt_us(st, mss);
        u64 ho_thresh = max_t(u64, max_t(u64, shift_thresh, 8000ULL), 3ULL * ho_pkt_us);
        bool at_min_cwnd = st->cwnd_q10 <= (((u64)COPA_V4_MIN_CWND_PKTS + 1ULL) << 10);
        bool floor_shifted = (recent_min_us > st->base_rtt_us + ho_thresh) ||
                             (at_min_cwnd && 4ULL * ho_pkt_us < st->base_rtt_us &&
                              standing_us > st->base_rtt_us + st->jitter_us + ho_thresh);
        bool j_jump_triggered = false;
        u64 gap = 4000000ULL << min_t(u8, st->anomaly_fail_streak, 3U);

        if (floor_shifted) {
            if (st->base_shift_since_us == 0ULL)
                st->base_shift_since_us = now_us;
            if (now_us >= st->base_shift_since_us + 2ULL * srtt_eff &&
                (st->last_anomaly_probe_us == 0ULL || now_us >= st->last_anomaly_probe_us + gap)) {
                st->last_anomaly_probe_us = now_us;
                st->base_shift_since_us = 0ULL;
                st->competitive = false;
                copa_v4_start_probe_empty(st, now_us, mss, false, true);
                return (u32)(st->cwnd_q10 >> 10);
            }
        } else {
            st->base_shift_since_us = 0ULL;
            if (recent_min_us <= st->base_rtt_us + shift_thresh)
                st->anomaly_fail_streak = 0U;
        }

        if (!copa_v4_fixed_j(&st->cfg) && st->first_empty_done) {
            u64 rmax_cwnd = copa_v4_mm_get(&st->recent_cwnd_max);
            bool starved_cwnd = (st->cwnd_q10 <= (10ULL << 10)) &&
                                (st->peak_bdp_q10 >= (20ULL << 10)) &&
                                (st->delta_q20 >= COPA_V4_DELTA_MAX_Q20 / 2U);
            bool shrunk = ((rmax_cwnd >= (25ULL << 10)) &&
                           (st->cwnd_q10 * 100ULL < rmax_cwnd * 50ULL) &&
                           (st->cwnd_q10 <= (20ULL << 10))) ||
                          starved_cwnd;
            if (shrunk) {
                if (st->j_jump_round_start_us == 0ULL)
                    st->j_jump_round_start_us = now_us;
                st->j_jump_dq_sum_us += dq_us;
                st->j_jump_dq_cnt++;
                if (now_us >= st->j_jump_round_start_us + srtt_eff && st->j_jump_dq_cnt > 0U) {
                    u64 mean_dq = div64_u64(st->j_jump_dq_sum_us, (u64)st->j_jump_dq_cnt);
                    st->j_jump_round_start_us = now_us;
                    st->j_jump_dq_sum_us = 0ULL;
                    st->j_jump_dq_cnt = 0U;
                    if (mean_dq > max_t(u64, st->dq_target_us,
                                        st->jitter_us + max_t(u64, 2500ULL, st->jitter_us / 2ULL))) {
                        if (++st->j_jump_rounds >= 2U &&
                            (st->last_anomaly_probe_us == 0ULL ||
                             now_us >= st->last_anomaly_probe_us + gap)) {
                            st->last_anomaly_probe_us = now_us;
                            st->j_jump_rounds = 0U;
                            st->j_jump_round_start_us = 0ULL;
                            st->competitive = false;
                            j_jump_triggered = true;
                        }
                    } else {
                        st->j_jump_rounds = 0U;
                    }
                }
            } else {
                st->j_jump_rounds = 0U;
                st->j_jump_round_start_us = 0ULL;
                st->j_jump_dq_sum_us = 0ULL;
                st->j_jump_dq_cnt = 0U;
            }
        }
        if (j_jump_triggered) {
            copa_v4_start_probe_empty(st, now_us, mss, false, true);
            return (u32)(st->cwnd_q10 >> 10);
        }
    }

    /* ==================== PHASE: CRUISE ==================== */
    if (!st->competitive) {
        if (st->delta_run_q20 > 0U)
            st->delta_q20 = st->delta_run_q20;

        /* (T1) Initial & (T2) 15-s aligned PROBE_EMPTY */
        if (!app_limited && st->loaded_since_us > 0ULL && !st->slow_start &&
            now_us >= st->loaded_since_us + max_t(u64, 3ULL * srtt_us, 200000ULL)) {
            bool severe_backlog = dq_us > max_t(u64, st->base_rtt_us * 2ULL, 50000ULL);
            if (!copa_v4_fixed_j(&st->cfg) && !st->first_empty_done && !severe_backlog) {
                copa_v4_start_probe_empty(st, now_us, mss, false, false);
                return (u32)(st->cwnd_q10 >> 10);
            }
            if (st->first_empty_done && !severe_backlog) {
                u64 slot = div64_u64(now_us, COPA_V4_EMPTY_PERIOD_US);
                u64 phase_us = now_us - slot * COPA_V4_EMPTY_PERIOD_US;
                bool fresh_slot = (!st->has_empty_slot || st->last_empty_slot != slot);
                bool board_req = st->board && (st->board->slot_req[slot & 3U] == slot + 1ULL);
                bool passive_recent = st->passive_j_at_us > 0ULL &&
                                      now_us < st->passive_j_at_us + 10000000ULL;
                bool need_refresh = !copa_v4_fixed_j(&st->cfg) ||
                                    (win_rtt_min_us > st->base_rtt_us +
                                                          max_t(u64, 1500ULL, st->base_rtt_us / 40ULL));
                if (slot > 0ULL && fresh_slot && phase_us < 500000ULL &&
                    (board_req || (!passive_recent && need_refresh))) {
                    st->has_empty_slot = true;
                    st->last_empty_slot = slot;
                    if (st->board && st->board->slot_req[slot & 3U] < slot + 1ULL)
                        st->board->slot_req[slot & 3U] = slot + 1ULL;
                    copa_v4_start_probe_empty(st, now_us, mss, true, false);
                    return (u32)(st->cwnd_q10 >> 10);
                }
            }
        }

        /* Feed RTT-anchored delivery-rate dispersion bins during steady cruise */
        if (!st->slow_start && st->base_rtt_us > 0ULL && now_us >= st->rate_suppress_until_us) {
            u64 dt_nom = clamp_t(u64, st->base_rtt_us, 25000ULL, 200000ULL);
            if (app_limited || st->velocity >= 4U)
                st->rate_bin_dirty = true;
            if (st->rate_bin_start_us != 0ULL && dq_us < st->rate_bin_min_dq_us)
                st->rate_bin_min_dq_us = dq_us;
            if (st->rate_bin_min_cwnd_q10 == 0ULL || st->cwnd_q10 < st->rate_bin_min_cwnd_q10)
                st->rate_bin_min_cwnd_q10 = st->cwnd_q10;
            if (st->cwnd_q10 > st->rate_bin_max_cwnd_q10)
                st->rate_bin_max_cwnd_q10 = st->cwnd_q10;
            st->rate_bin_bytes += (u64)acked_pkts * (u64)mss;
            if (st->rate_bin_start_us == 0ULL) {
                st->rate_bin_start_us = now_us;
                st->rate_bin_bytes = 0ULL;
                st->rate_bin_dirty = app_limited || (st->velocity >= 4U);
                st->rate_bin_min_dq_us = dq_us;
                st->rate_bin_min_cwnd_q10 = st->cwnd_q10;
                st->rate_bin_max_cwnd_q10 = st->cwnd_q10;
            } else if (now_us >= st->rate_bin_start_us + dt_nom) {
                u64 dt = now_us - st->rate_bin_start_us;
                if (st->rate_bin_bytes > 0ULL && dt > 0ULL) {
                    u64 r_bps = div64_u64(st->rate_bin_bytes * 1000000ULL, dt);
                    u64 ref_rate = (st->rate_cnt > 0U)
                                       ? st->rate_ring[(st->rate_head + COPA_V4_RATE_RING_SZ - 1U) %
                                                       COPA_V4_RATE_RING_SZ]
                                       : st->bw_ewma_bps;
                    bool sender_starved = (st->rate_bin_min_dq_us <= st->jitter_us + 1000ULL) &&
                                          (ref_rate > 0ULL) &&
                                          (r_bps * 100ULL < ref_rate * 90ULL);
                    bool cwnd_swing = (st->rate_bin_min_cwnd_q10 > 0ULL) &&
                                      (st->rate_bin_max_cwnd_q10 * 100ULL > st->rate_bin_min_cwnd_q10 * 120ULL);
                    if (!st->rate_bin_dirty && !sender_starved && !cwnd_swing && dt <= 2ULL * dt_nom)
                        copa_v4_push_rate_bin(st, r_bps, dt);
                }
                st->rate_bin_start_us = now_us;
                st->rate_bin_bytes = 0ULL;
                st->rate_bin_dirty = app_limited || (st->velocity >= 4U);
                st->rate_bin_min_dq_us = dq_us;
                st->rate_bin_min_cwnd_q10 = st->cwnd_q10;
                st->rate_bin_max_cwnd_q10 = st->cwnd_q10;
            }
        }

        /* Outer-loop 4-RTT cruise sampling */
        if (!low_flight && !st->slow_start && st->first_empty_done &&
            (!app_limited || dq_us > max_t(u64, st->dq_target_us, st->jitter_us + 5000ULL))) {
            if (st->cycle_rounds >= 1U && !st->cycle_dirty) {
                st->cycle_dq_sum_us += dq_us;
                st->cycle_acks++;
            }
            if (now_us >= st->cycle_round_start_us + srtt_eff) {
                st->cycle_round_start_us = now_us;
                st->cycle_rounds++;
                if (st->cycle_rounds >= 4U) {
                    if (!st->cycle_dirty && st->cycle_acks >= 4ULL)
                        copa_v4_outer_update(st, mss);
                    copa_v4_reset_cycle(st, now_us);
                }
            }
        }
    } else {
        /* Competitive mode (TCPCOOP): additive 1/delta increase per RTT, capped by 3*R0 guard */
        u64 bloat_ceil = max_t(u64, 3ULL * st->base_rtt_us, 90000ULL);
        if (st->delta_q20 < 52429U && dq_us > bloat_ceil) {
            if (dq_us > (bloat_ceil * 3ULL) / 2ULL)
                st->delta_q20 = min_t(u32, (st->delta_q20 * 105U) / 100U, 52429U);
        } else {
            u64 inv_q10 = div64_u64(1ULL << 30, max_t(u32, st->delta_q20, 1U));
            u64 add_q10 = div64_u64((u64)acked_pkts << 20, max_t(u64, st->cwnd_q10, 1024ULL));
            st->delta_q20 = (u32)div64_u64(1ULL << 30, max_t(u64, inv_q10 + add_q10, 1ULL));
            if (st->delta_q20 < COPA_V4_DELTA_MIN_Q20)
                st->delta_q20 = COPA_V4_DELTA_MIN_Q20;
        }
    }

    /* ==================== Module 4: Pure Copa Inner Loop ==================== */
    if (dq_us == 0ULL) {
        increase = true;
    } else {
        u64 denom = (u64)st->delta_q20 * dq_us;
        u64 target_q10 = denom > 0ULL ? div64_u64(standing_us << 30, denom)
                                      : ((u64)COPA_V4_MAX_CWND_PKTS << 10);
        increase = (target_q10 >= st->cwnd_q10);
    }

    if (app_limited) {
        if (increase || low_flight)
            return (u32)(st->cwnd_q10 >> 10);
        {
            u64 app_ok = st->dq_target_us > 0ULL
                             ? max_t(u64, st->dq_target_us, st->jitter_us + 2000ULL)
                             : max_t(u64, st->jitter_us + 2000ULL,
                                     min_t(u64, st->base_rtt_us / 6ULL, 10000ULL));
            if (dq_us <= app_ok)
                return (u32)(st->cwnd_q10 >> 10);
        }
    }

    /* Velocity update (once per SRTT) */
    if (!(increase && st->slow_start)) {
        if (st->last_rec_time_us == 0ULL) {
            st->last_rec_time_us = now_us;
            st->last_rec_cwnd_q10 = st->cwnd_q10;
        } else if (now_us >= st->last_rec_time_us + srtt_us) {
            u8 dir = (st->cwnd_q10 > st->last_rec_cwnd_q10) ? COPA_V4_DIR_UP : COPA_V4_DIR_DOWN;
            if (dir != st->direction) {
                st->velocity = 1U;
                st->same_direction = 0U;
            } else {
                u32 thresh = 3U;
                st->same_direction++;
                if (st->dq_target_us > 0ULL && dir == COPA_V4_DIR_UP &&
                    dq_us * 2ULL < st->dq_target_us)
                    thresh = 1U;
                if (st->same_direction >= thresh && st->velocity < (1U << 20))
                    st->velocity <<= 1;
            }
            {
                u64 cap = ((u64)st->delta_q20 * st->cwnd_q10) >> 30;
                while (st->velocity > 1U && (u64)st->velocity > cap)
                    st->velocity >>= 1;
            }
            st->direction = dir;
            st->last_rec_time_us = now_us;
            st->last_rec_cwnd_q10 = st->cwnd_q10;
        }
    }

    if (increase) {
        st->ss_confirm_since_us = 0ULL;
        st->ss_high_dq_acks = 0U;
        st->ss_high_dq_since_us = 0ULL;
        st->dec_round_start_us = 0ULL;
        if (st->slow_start) {
            st->cwnd_q10 += (u64)acked_pkts << 10;
        } else {
            u64 num = (u64)acked_pkts * (u64)st->velocity;
            u64 denom = max_t(u64, ((u64)st->delta_q20 * st->cwnd_q10) >> 20, 1ULL);
            st->cwnd_q10 += div64_u64(num << 20, denom);
        }
    } else {
        if (st->slow_start) {
            u64 jguard = max_t(u64, st->jitter_us + 4000ULL,
                               min_t(u64, st->base_rtt_us / 4ULL, 10000ULL));
            if (dq_us < jguard) {
                st->ss_high_dq_acks = 0U;
                st->ss_high_dq_since_us = 0ULL;
                if (st->ss_confirm_since_us == 0ULL)
                    st->ss_confirm_since_us = now_us;
                if (now_us < st->ss_confirm_since_us + max_t(u64, srtt_us, 20000ULL))
                    return (u32)(st->cwnd_q10 >> 10);
            } else {
                if (st->ss_high_dq_since_us == 0ULL)
                    st->ss_high_dq_since_us = now_us;
                st->ss_high_dq_acks++;
                if (st->ss_high_dq_acks < 2U ||
                    now_us < st->ss_high_dq_since_us + min_t(u64, srtt_us / 4ULL, 25000ULL))
                    return (u32)(st->cwnd_q10 >> 10);
            }
            st->ss_confirm_since_us = 0ULL;
            st->ss_high_dq_acks = 0U;
            st->ss_high_dq_since_us = 0ULL;
        }
        st->slow_start = false;
        {
            u64 num = (u64)acked_pkts * (u64)st->velocity;
            u64 denom = max_t(u64, ((u64)st->delta_q20 * st->cwnd_q10) >> 20, 1ULL);
            u64 step_q10 = div64_u64(num << 20, denom);

            if (st->dec_round_start_us == 0ULL || now_us >= st->dec_round_start_us + srtt_eff) {
                st->dec_round_start_us = now_us;
                st->dec_round_floor_q10 = max_t(u64, st->cwnd_q10 >> 1,
                                                (u64)COPA_V4_MIN_CWND_PKTS << 10);
            }
            if (st->cwnd_q10 > step_q10)
                st->cwnd_q10 -= step_q10;
            else
                st->cwnd_q10 = (u64)COPA_V4_MIN_CWND_PKTS << 10;
            if (st->cwnd_q10 < st->dec_round_floor_q10)
                st->cwnd_q10 = st->dec_round_floor_q10;
        }
    }

    st->cwnd_q10 = clamp_t(u64, st->cwnd_q10,
                           (u64)COPA_V4_MIN_CWND_PKTS << 10,
                           (u64)COPA_V4_MAX_CWND_PKTS << 10);
    return (u32)(st->cwnd_q10 >> 10);
}

#endif /* COPA_AUTO_V4_H */
