/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copa-Auto v5: Single-loop direct-delay congestion control (pure 64-bit integer C).
 *
 * Clean-slate redesign eliminating the delta outer loop, OLS/Richardson spectral
 * estimator, and two-stage PROBE_EMPTY state machine:
 *   1. Single-loop physical AIMD on cwnd targeting d_target(W) = j + w_opt + d_fair(W):
 *        - d_q <= d_target: AI (+v pkts/RTT; v=1 in steady state, doubles after 3 up RTTs)
 *        - d_q >  d_target: exact physical drain MD (-beta * (d_q - d_target)/(R0 + d_q) * acked)
 *        - Default mode is 100% loss-insensitive (only RTO persistent congestion resets).
 *        - Optional delay-triggered competitive mode (copa-auto-v5 vs copa-auto-v5-nc).
 *   2. Robust fading dispersion k (zero array, zero OLS):
 *        - 2-bin average kills periodic ACK-agg/TDD boundary jitter.
 *        - Non-overlapping block relative step d_n minus slow EWMA mean d_bar kills ramps.
 *        - L1 MAD EWMA resists bandwidth step drops; k_hat = 0.75 * dt * mad^2 -> w_opt.
 *   3. Unified lightweight 2-RTT PROBE_RTT:
 *        - Passive low-flight observer updates (R0, j) for free on bursty/short flows.
 *        - Active PROBE_RTT fires only when loaded (10s R0 expiry, R0 handover jump, or
 *          starved cwnd with persistent excess d_q). Zero probes on short HTTP/2/app flows.
 */
#ifndef COPA_AUTO_V5_H
#define COPA_AUTO_V5_H

#include "copa_auto_math.h"

#define COPA_V5_MIN_CWND_PKTS     4U
#define COPA_V5_MAX_CWND_PKTS     1000000U
#define COPA_V5_MAX_JITTER_US     25000ULL    /* 25 ms cap on non-queue jitter floor j */
#define COPA_V5_MIN_RTT_WIN_US    10000000ULL /* 10 s sliding min-RTT window */
#define COPA_V5_PROBE_PERIOD_US   10000000ULL /* 10 s min gap between periodic PROBE_RTT */

/* Kathleen Nichols 3-sample windowed min/max filter */
struct copa_v5_mm_sample {
    u64 t;
    u64 v;
};

struct copa_v5_minmax {
    struct copa_v5_mm_sample s[3];
    bool init;
};

static inline u64 copa_v5_mm_get(const struct copa_v5_minmax *m)
{
    return m->init ? m->s[0].v : 0ULL;
}

static inline void copa_v5_mm_reset(struct copa_v5_minmax *m, u64 t, u64 v)
{
    m->s[0].t = m->s[1].t = m->s[2].t = t;
    m->s[0].v = m->s[1].v = m->s[2].v = v;
    m->init = true;
}

static inline void copa_v5_mm_subwin(struct copa_v5_minmax *m, u64 win, u64 t, u64 v)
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

static inline u64 copa_v5_mm_min(struct copa_v5_minmax *m, u64 win, u64 t, u64 v)
{
    if (!m->init || v <= m->s[0].v || (t >= m->s[2].t && (t - m->s[2].t) > win)) {
        copa_v5_mm_reset(m, t, v);
        return v;
    }
    if (v <= m->s[1].v) {
        m->s[2].t = m->s[1].t = t;
        m->s[2].v = m->s[1].v = v;
    } else if (v <= m->s[2].v) {
        m->s[2].t = t;
        m->s[2].v = v;
    }
    copa_v5_mm_subwin(m, win, t, v);
    return m->s[0].v;
}

static inline u64 copa_v5_mm_max(struct copa_v5_minmax *m, u64 win, u64 t, u64 v)
{
    if (!m->init || v >= m->s[0].v || (t >= m->s[2].t && (t - m->s[2].t) > win)) {
        copa_v5_mm_reset(m, t, v);
        return v;
    }
    if (v >= m->s[1].v) {
        m->s[2].t = m->s[1].t = t;
        m->s[2].v = m->s[1].v = v;
    } else if (v >= m->s[2].v) {
        m->s[2].t = t;
        m->s[2].v = v;
    }
    copa_v5_mm_subwin(m, win, t, v);
    return m->s[0].v;
}

struct copa_v5_cfg {
    bool mode_switching; /* true: copa-auto-v5 (competitive mode ON); false: -nc */
    s32  jitter_us;      /* < 0: auto PROBE_RTT; >= 0: fixed j [us] */
    u32  theta_milli;    /* 500 = 0.50 power-optimal; [10, 995] */
};

struct copa_v5_state {
    struct copa_v5_cfg cfg;

    /* Single-loop window & pacing state */
    u64  cwnd_q10;         /* packets << 10 */
    bool slow_start;
    u64  ss_over_since_us;
    u32  ss_over_acks;
    u32  velocity;
    u32  up_rtts;
    u64  vel_round_start_us;
    u64  dec_round_start_us;
    u64  dec_round_floor_q10;
    u64  last_md_us;

    /* RTT & rate observers */
    struct copa_v5_minmax win_rtt_min;
    struct copa_v5_minmax recent_rtt_min;
    struct copa_v5_minmax rtt_standing;
    struct copa_v5_minmax rtt_max;
    struct copa_v5_minmax recent_cwnd_max;
    u64  base_rtt_us;      /* R0 [us] */
    u64  standing_us;
    u64  srtt_us;
    u64  dq_us;            /* standing_us - base_rtt_us */
    u64  last_time_us;
    u64  loaded_since_us;
    u64  last_loaded_ack_us;
    bool last_ack_app_limited;
    u64  bw_ewma_bps;
    u64  recent_deliv_bps;
    u64  peak_bdp_q10;
    u32  last_mss;

    /* Module 2: Zero-array 2-bin smoothed L1 MAD fading estimator */
    u64  bin_start_us;
    u64  bin_bytes;
    bool bin_dirty;
    u64  bin_min_dq_us;
    u64  prev_r_bps;
    u64  prev_dt_us;
    bool has_pair;
    u64  prev_block_bps;
    s64  d_bar_q10;        /* EWMA of signed relative block step d_n in Q10 */
    u64  mad_q10;          /* EWMA of |d_n| in Q10 */
    u64  d_sq_q20;         /* EWMA of d_n^2 in Q20 (distribution-free L2 energy) */
    u64  k_suppress_until_us;
    u64  k_us;             /* estimated k = (dt/2) * CV^2_hat [us] */
    u64  w_opt_us;         /* closed-form optimal queue margin [us] */
    u64  dq_target_us;     /* active target d_target(W) [us] */

    /* Module 3: Passive low-flight observer + unified 2-RTT PROBE_RTT */
    u64  jitter_us;        /* j [us] */
    bool has_jitter;
    u64  low_win_start_us;
    u64  low_min_us;
    u32  low_samples;
    u64  j_round_start_us;
    u64  j_round_max_dq_us;
    u32  low_j_streak;
    u64  low_j_sum_us;

    bool in_probe;
    bool probe_is_anomaly;
    u64  probe_start_us;
    u64  probe_deadline_us;
    u64  probe_saved_cwnd_q10;
    u64  probe_ref_bw_bps;
    u64  probe_pacing_bps;
    u64  probe_min_rtt_us;
    u64  probe_prev_cum_min_us;
    u64  probe_first_round_min_us;
    u64  probe_prev_round_min_us;
    u64  probe_round_min_us;
    u64  probe_round_start_us;
    u32  probe_rounds;
    u32  probe_flat_rounds;
    u32  probe_no_drop_rounds;
    u64  probe_stand_sum_us;
    u64  probe_stand_sq_sum;
    u64  probe_last_sample_us;
    u32  probe_stand_cnt;
    u64  last_probe_us;
    u64  shift_since_us;
    u64  shrunk_round_start_us;
    u32  shrunk_rounds;
    u8   anomaly_backoff;

    /* Opt-in delay-triggered competitive mode (copa-auto-v5 only) */
    bool competitive;
    u64  last_nearly_empty_us;
    u64  last_comp_loss_us;
};

static inline bool copa_v5_fixed_j(const struct copa_v5_cfg *cfg)
{
    return cfg->jitter_us >= 0;
}

static inline u64 copa_v5_fixed_j_us(const struct copa_v5_cfg *cfg)
{
    return cfg->jitter_us > 0 ? min_t(u64, (u64)cfg->jitter_us, 100000ULL) : 0ULL;
}

static inline void copa_v5_reset_velocity(struct copa_v5_state *st)
{
    st->velocity = 1U;
    st->up_rtts = 0U;
    st->vel_round_start_us = 0ULL;
}

static inline void copa_v5_reset_k_bin(struct copa_v5_state *st)
{
    st->bin_start_us = 0ULL;
    st->bin_bytes = 0ULL;
    st->bin_dirty = false;
    st->bin_min_dq_us = 0ULL;
    st->has_pair = false;
    st->prev_block_bps = 0ULL;
}

static inline void copa_v5_init(struct copa_v5_state *st,
                                struct copa_v5_cfg cfg,
                                u64 now_us,
                                u32 init_cwnd_pkts)
{
    u32 cwnd = max_t(u32, init_cwnd_pkts, COPA_V5_MIN_CWND_PKTS);

    __builtin_memset(st, 0, sizeof(*st));
    if (cfg.theta_milli < 10U || cfg.theta_milli > 995U)
        cfg.theta_milli = 500U;

    st->cfg = cfg;
    st->cwnd_q10 = (u64)cwnd << 10;
    st->slow_start = true;
    st->velocity = 1U;
    st->last_time_us = now_us;
    st->last_nearly_empty_us = now_us;
    st->last_probe_us = 0ULL;
    st->last_mss = 1448U;

    if (copa_v5_fixed_j(&cfg)) {
        st->has_jitter = true;
        st->jitter_us = copa_v5_fixed_j_us(&cfg);
    }
}

/* Reference packet serialization time [us] (peak-anchored so starved cwnd won't inflate it) */
static inline u64 copa_v5_pkt_us(const struct copa_v5_state *st, u32 mss)
{
    u64 bw = max_t(u64, st->bw_ewma_bps, st->recent_deliv_bps);

    if (st->peak_bdp_q10 > 0ULL && st->base_rtt_us > 0ULL && mss > 0U) {
        u64 peak_bytes = (st->peak_bdp_q10 * (u64)mss) >> 10;
        u64 peak_bw = div64_u64(peak_bytes * 1000000ULL, st->base_rtt_us);
        if (peak_bw / 4ULL > bw)
            bw = peak_bw / 4ULL;
    }
    if (bw == 0ULL || mss == 0U)
        return 0ULL;
    return min_t(u64, div64_u64((u64)mss * 1000000ULL, bw), 30000ULL);
}

/* Compute active single-loop target queueing delay d_target(W) [us] */
static inline u64 copa_v5_compute_target_dq(const struct copa_v5_state *st, u32 mss)
{
    u64 base = st->base_rtt_us;
    u64 j = st->jitter_us;
    u64 pkt_us = copa_v5_pkt_us(st, mss);
    u64 alpha_us = clamp_t(u64, base / 4ULL, 2000ULL, 40000ULL);
    u64 cwnd_pkts = max_t(u64, st->cwnd_q10 >> 10, 1ULL);
    u64 sqrt_w_q4 = max_t(u64, int_sqrt64(cwnd_pkts << 8), 16ULL);
    u64 d_fair_us = div64_u64(alpha_us << 4, sqrt_w_q4);
    u64 floor_us = max_t(u64, 2ULL * pkt_us, j / 4ULL);

    if (d_fair_us < floor_us)
        d_fair_us = floor_us;
    return j + st->w_opt_us + d_fair_us;
}

static inline u64 copa_v5_pacing_rate_bps(const struct copa_v5_state *st, u32 mss)
{
    u64 stand = st->standing_us;
    u64 cwnd_bytes = (st->cwnd_q10 * (u64)mss) >> 10;

    if (st->in_probe && st->probe_pacing_bps > 0ULL)
        return st->probe_pacing_bps;
    if (stand == 0ULL)
        return 0ULL;
    /* Standard 2.0x Copa pacing: cwnd bounds in-flight bytes while HTTP/2 bursts avoid pacing lag */
    return div64_u64(cwnd_bytes * 2000000ULL, stand);
}

/* Commit confirmed upward R0 transition (e.g. LEO / cellular handover) */
static inline void copa_v5_commit_base_rtt(struct copa_v5_state *st, u64 now_us, u64 new_base)
{
    st->base_rtt_us = new_base;
    copa_v5_mm_reset(&st->win_rtt_min, now_us, new_base);
    copa_v5_mm_reset(&st->recent_rtt_min, now_us, new_base);
    st->competitive = false;
    st->last_nearly_empty_us = now_us;
    st->shift_since_us = 0ULL;
    st->shrunk_rounds = 0U;
    st->anomaly_backoff = 0U;
    st->d_bar_q10 = 0LL;
    st->mad_q10 = 0ULL;
    st->d_sq_q20 = 0ULL;
    st->k_us = 0ULL;
    st->w_opt_us = 0ULL;
    copa_v5_reset_k_bin(st);
}

/*
 * Module 2: Zero-array 2-bin triangle-gated L2 CV^2 fading estimator.
 * Feed one clean bin rate r_bps over duration dt_us.
 */
static inline void copa_v5_feed_k_bin(struct copa_v5_state *st, u64 r_bps, u64 dt_us, u32 mss)
{
    if (!st->has_pair) {
        st->prev_r_bps = r_bps;
        st->prev_dt_us = dt_us;
        st->has_pair = true;
        return;
    }

    {
        u64 block_bps = (st->prev_r_bps + r_bps) >> 1;
        u64 avg_dt_us = (st->prev_dt_us + dt_us) >> 1;

        st->has_pair = false;
        if (st->prev_block_bps > 0ULL && block_bps > 0ULL) {
            u64 sum_bps = block_bps + st->prev_block_bps;
            s64 diff_bps = (s64)block_bps - (s64)st->prev_block_bps;
            s64 d_q10 = clamp_t(s64, div64_s64(diff_bps * 2048LL, (s64)sum_bps), -1024LL, 1024LL);
            u64 abs_d = (u64)((d_q10 >= 0LL) ? d_q10 : -d_q10);
            u64 abs_bar, osc_q10, k_us = 0ULL, w_opt;

            /*
             * Triangle-gated L2 squared coefficient of variation (CV^2) estimator:
             *   d_bar = EWMA(d_n),  M = EWMA(|d_n|),  S = EWMA(d_n^2) (gamma = 1/8).
             *   Purity psi = (M - |d_bar|)^+ / M = osc / M in [0, 1].
             *   CV^2_hat = c_gamma * psi^2 * min(S, 3 * M^2),
             *     where c_gamma = (1 - 1/sqrt(120))^{-2} ~= 121/100 (analytical telescoping factor)
             *     and the Cauchy-Schwarz kurtosis cap 3*M^2 blocks isolated-step+noise leakage
             *     while staying inactive for square-wave (1.0), uniform (1.33), Gaussian (1.57),
             *     and Laplace (2.0) fading distributions.
             *   k_hat = (dt_eff / 2) * CV^2_hat.
             */
            st->d_bar_q10 = div64_s64(7LL * st->d_bar_q10 + d_q10, 8LL);
            st->mad_q10 = (7ULL * st->mad_q10 + abs_d) >> 3;
            st->d_sq_q20 = (7ULL * st->d_sq_q20 + abs_d * abs_d) >> 3;
            abs_bar = (u64)((st->d_bar_q10 >= 0LL) ? st->d_bar_q10 : -st->d_bar_q10);
            osc_q10 = (st->mad_q10 > abs_bar) ? (st->mad_q10 - abs_bar) : 0ULL;

            if (st->mad_q10 > 0ULL && osc_q10 > 0ULL) {
                u64 m2 = st->mad_q10 * st->mad_q10;
                u64 s_cap = min_t(u64, st->d_sq_q20, 3ULL * m2);
                u64 cv2_q20 = div64_u64(osc_q10 * osc_q10 * s_cap * 121ULL, m2 * 100ULL);
                u64 dt_eff = min_t(u64, avg_dt_us, 150000ULL);
                k_us = (dt_eff * cv2_q20) >> 21;
                k_us = min_t(u64, k_us, 1000000ULL);
            }

            (void)mss;
            if (osc_q10 < 70ULL || k_us < 50ULL) {
                st->k_us = 0ULL;
                st->w_opt_us = 0ULL;
            } else {
                u64 r0_eff = st->base_rtt_us + st->jitter_us;
                w_opt = copa_target_dq_us(0ULL, k_us, r0_eff, st->cfg.theta_milli);
                st->k_us = k_us;
                st->w_opt_us = min_t(u64, w_opt, max_t(u64, st->base_rtt_us, 1000ULL));
            }
        }
        st->prev_block_bps = block_bps;
    }
}

/* Loss handler: default mode is 100% loss-insensitive except RTO persistent congestion */
static inline void copa_v5_on_loss(struct copa_v5_state *st, u64 now_us, bool persistent)
{
    if (persistent) {
        st->in_probe = false;
        st->probe_pacing_bps = 0ULL;
        st->competitive = false;
        st->last_nearly_empty_us = now_us;
        st->cwnd_q10 = (u64)COPA_V5_MIN_CWND_PKTS << 10;
        st->slow_start = true;
        st->ss_over_since_us = 0ULL;
        st->ss_over_acks = 0U;
        st->loaded_since_us = 0ULL;
        st->peak_bdp_q10 = 0ULL;
        st->dec_round_start_us = 0ULL;
        st->last_md_us = 0ULL;
        copa_v5_reset_velocity(st);
        copa_v5_reset_k_bin(st);
        return;
    }

    if (!st->competitive)
        return;

    /* Competitive mode: CUBIC-friendly 0.7x backoff, at most once per SRTT */
    if (st->last_comp_loss_us > 0ULL && now_us < st->last_comp_loss_us + st->srtt_us)
        return;
    st->cwnd_q10 = max_t(u64, (st->cwnd_q10 * 7ULL) / 10ULL,
                         (u64)COPA_V5_MIN_CWND_PKTS << 10);
    st->last_comp_loss_us = now_us;
    copa_v5_reset_velocity(st);
}

/* Passive empty-pipe observer on low-flight / app-limited ACKs (zero probe tax) */
static inline void copa_v5_observe_empty(struct copa_v5_state *st,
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

    if (copa_v5_fixed_j(&st->cfg))
        return;

    if (st->low_min_us <= base + COPA_V5_MAX_JITTER_US + 5000ULL) {
        u64 j = (st->low_min_us > base)
                    ? min_t(u64, st->low_min_us - base, COPA_V5_MAX_JITTER_US)
                    : 0ULL;
        st->jitter_us = st->has_jitter ? (3ULL * st->jitter_us + j) / 4ULL : j;
        st->has_jitter = true;
        st->low_j_streak = 0U;
        st->low_j_sum_us = 0ULL;
    }
}

/* Module 3: Unified lightweight 2-RTT PROBE_RTT */
static inline void copa_v5_start_probe_rtt(struct copa_v5_state *st,
                                           u64 now_us,
                                           u32 mss,
                                           bool anomaly)
{
    u64 srtt = max_t(u64, st->srtt_us, 10000ULL);
    u64 base = st->base_rtt_us ? st->base_rtt_us : srtt;
    u64 cwnd_bytes = (st->cwnd_q10 * (u64)mss) >> 10;
    u64 cwnd_rate = div64_u64(cwnd_bytes * 1000000ULL, max_t(u64, st->standing_us, base));
    u64 tight_bw = st->bw_ewma_bps;
    u64 ref_bw, min_rate, max_dur, dur;

    if (st->recent_deliv_bps > 0ULL && (tight_bw == 0ULL || st->recent_deliv_bps < tight_bw))
        tight_bw = st->recent_deliv_bps;
    ref_bw = (tight_bw > 0ULL) ? min_t(u64, tight_bw, (cwnd_rate * 3ULL) / 2ULL) : cwnd_rate;
    min_rate = div64_u64((u64)COPA_V5_MIN_CWND_PKTS * (u64)mss * 1000000ULL, srtt);
    max_dur = anomaly ? clamp_t(u64, 5ULL * srtt, 600000ULL, 2400000ULL)
                      : clamp_t(u64, 4ULL * srtt, 300000ULL, 1000000ULL);
    dur = clamp_t(u64, 4ULL * srtt, 150000ULL, max_dur);

    st->in_probe = true;
    st->probe_is_anomaly = anomaly;
    st->probe_start_us = now_us;
    st->probe_deadline_us = now_us + dur;
    st->probe_saved_cwnd_q10 = st->cwnd_q10;
    st->probe_ref_bw_bps = ref_bw;
    st->probe_pacing_bps = max_t(u64, (ref_bw * 75ULL) / 100ULL, min_rate);

    st->probe_min_rtt_us = 0ULL;
    st->probe_prev_cum_min_us = 0ULL;
    st->probe_first_round_min_us = 0ULL;
    st->probe_prev_round_min_us = 0ULL;
    st->probe_round_min_us = 0ULL;
    st->probe_round_start_us = now_us;
    st->probe_rounds = 0U;
    st->probe_flat_rounds = 0U;
    st->probe_no_drop_rounds = 0U;
    st->probe_stand_sum_us = 0ULL;
    st->probe_stand_sq_sum = 0ULL;
    st->probe_last_sample_us = 0ULL;
    st->probe_stand_cnt = 0U;
    st->last_probe_us = now_us;
}

static inline void copa_v5_finish_probe_rtt(struct copa_v5_state *st, u64 now_us)
{
    u64 base = st->base_rtt_us;
    u64 win_min_us = copa_v5_mm_get(&st->win_rtt_min);
    u64 latest_round_min = (st->probe_round_min_us > st->probe_prev_round_min_us &&
                            st->probe_prev_round_min_us > st->probe_first_round_min_us)
                               ? st->probe_round_min_us
                               : (st->probe_prev_round_min_us ? st->probe_prev_round_min_us
                                                              : st->probe_round_min_us);
    bool queue_growing = (st->probe_saved_cwnd_q10 > (8ULL << 10)) &&
                         (base > 0ULL) &&
                         (st->probe_first_round_min_us > 0ULL) &&
                         (latest_round_min >
                          st->probe_first_round_min_us +
                              max_t(u64, 5000ULL, st->probe_first_round_min_us / 8ULL));
    bool base_rose = false;
    bool j_lifted = false;

    if (!queue_growing && base > 0ULL && st->probe_min_rtt_us > 0ULL) {
        u64 pkt_us = copa_v5_pkt_us(st, st->last_mss);
        u64 rose_thresh = max_t(u64, max_t(u64, 5000ULL, (base * 15ULL) / 100ULL), 3ULL * pkt_us);
        u64 stuck_thresh = max_t(u64, max_t(u64, 10000ULL, base / 4ULL), 3ULL * pkt_us);
        bool flat_rose = (st->probe_flat_rounds >= 2U) &&
                         (st->probe_min_rtt_us > base + rose_thresh);
        bool stuck_rose = (st->probe_no_drop_rounds >= 2U) &&
                          (st->probe_saved_cwnd_q10 <= (6ULL << 10)) &&
                          (st->probe_min_rtt_us > base + stuck_thresh);
        bool win_rose = st->probe_is_anomaly &&
                        (st->probe_rounds >= 2U) &&
                        (win_min_us > base + rose_thresh) &&
                        (st->probe_min_rtt_us > base + rose_thresh);
        if (flat_rose || stuck_rose || win_rose) {
            u64 lifted = (!flat_rose && !stuck_rose && win_rose)
                             ? min_t(u64, win_min_us, st->probe_min_rtt_us)
                             : st->probe_min_rtt_us;
            copa_v5_commit_base_rtt(st, now_us, lifted);
            base_rose = true;
        } else if (st->probe_min_rtt_us < base) {
            st->base_rtt_us = st->probe_min_rtt_us;
        }
    }

    if (!queue_growing && !base_rose && !copa_v5_fixed_j(&st->cfg) && st->probe_stand_cnt >= 2U) {
        u64 cur_base = st->base_rtt_us;
        u64 old_j = st->jitter_us;
        /* 1-sigma upper envelope (mean + std) of empty-pipe dq_us: 0 on wired, covers jitter peaks */
        u64 mean_j = div64_u64(st->probe_stand_sum_us, (u64)st->probe_stand_cnt);
        u64 mean_sq = (mean_j >> 4) * (mean_j >> 4);
        u64 avg_sq = div64_u64(st->probe_stand_sq_sum, (u64)st->probe_stand_cnt);
        u64 std_j = (avg_sq > mean_sq) ? (int_sqrt64(avg_sq - mean_sq) << 4) : 0ULL;
        u64 raw_j = mean_j + std_j;
        u64 pace_gap_us = (st->probe_pacing_bps > 0ULL && st->last_mss > 0U)
                              ? min_t(u64,
                                      div64_u64((u64)st->last_mss * 1000000ULL,
                                                st->probe_pacing_bps),
                                      40000ULL)
                              : 0ULL;
        u64 floor_excess = (st->probe_min_rtt_us > cur_base)
                               ? (st->probe_min_rtt_us - cur_base)
                               : 0ULL;
        u64 delack_bias = min_t(u64, pace_gap_us, floor_excess);
        u64 meas_j = (raw_j > delack_bias) ? (raw_j - delack_bias) : 0ULL;

        u64 j_cap = min_t(u64, COPA_V5_MAX_JITTER_US, max_t(u64, cur_base * 2ULL, 10000ULL));
        meas_j = min_t(u64, meas_j, j_cap);
        if (!st->has_jitter || (st->probe_is_anomaly && meas_j > old_j + 1500ULL) ||
            (meas_j <= 500ULL && old_j >= 1500ULL))
            st->jitter_us = meas_j;
        else
            st->jitter_us = (old_j + meas_j) >> 1;

        if (st->jitter_us > old_j + 1500ULL)
            j_lifted = true;
        st->has_jitter = true;
        st->low_j_streak = 0U;
        st->low_j_sum_us = 0ULL;
    }

    if (base_rose || j_lifted)
        st->anomaly_backoff = 0U;
    else if (st->probe_is_anomaly && st->anomaly_backoff < 4U)
        st->anomaly_backoff++;

    /* Restore cwnd smoothly (if R0 or j just rose after starvation, recover toward BDP) */
    {
        u64 restore_q10 = st->probe_saved_cwnd_q10;
        u64 ref_bw = max_t(u64, st->probe_ref_bw_bps,
                           max_t(u64, st->bw_ewma_bps, st->recent_deliv_bps));

        if ((base_rose || j_lifted) && copa_v5_mm_get(&st->recent_cwnd_max) > restore_q10)
            restore_q10 = copa_v5_mm_get(&st->recent_cwnd_max);
        if (ref_bw > 0ULL && st->last_mss > 0U && st->base_rtt_us > 0ULL) {
            u64 tgt_rtt = st->base_rtt_us +
                          max_t(u64, copa_v5_compute_target_dq(st, st->last_mss),
                                st->jitter_us + 2000ULL);
            u64 bdp_bytes = div64_u64(ref_bw * tgt_rtt, 1000000ULL);
            u64 bdp_q10 = div64_u64(bdp_bytes << 10, (u64)st->last_mss);
            u64 cap_q10 = (bdp_q10 * 105ULL) / 100ULL + (2ULL << 10);
            if (cap_q10 < restore_q10)
                restore_q10 = cap_q10;
        }
        st->cwnd_q10 = max_t(u64, restore_q10, (u64)COPA_V5_MIN_CWND_PKTS << 10);
        /* Re-enter slow start if jitter discovery broke starvation at small cwnd */
        if (j_lifted && st->cwnd_q10 <= (24ULL << 10)) {
            st->slow_start = true;
            st->ss_over_since_us = 0ULL;
            st->ss_over_acks = 0U;
        }
    }

    st->in_probe = false;
    st->probe_pacing_bps = 0ULL;
    st->last_nearly_empty_us = now_us;
    st->dec_round_start_us = 0ULL;
    st->last_md_us = 0ULL;
    st->shrunk_rounds = 0U;
    st->k_suppress_until_us = now_us + max_t(u64, 2ULL * st->srtt_us, 40000ULL);
    copa_v5_reset_k_bin(st);
    copa_v5_reset_velocity(st);
}

/* Optional delay-only competitive mode check (enabled for copa-auto-v5, off for -nc) */
static inline void copa_v5_update_mode(struct copa_v5_state *st, u64 now_us, u64 recent_min_us)
{
    u64 base = st->base_rtt_us;
    u64 rtt_max_us = copa_v5_mm_get(&st->rtt_max);
    u64 shift_thresh = max_t(u64, 5000ULL, (base * 15ULL) / 100ULL);
    bool floor_shifted = (base > 0ULL) &&
                         (recent_min_us > base + max_t(u64, shift_thresh, 10000ULL)) &&
                         (st->anomaly_backoff == 0U) &&
                         (st->last_probe_us == 0ULL || now_us >= st->last_probe_us + 4000000ULL);
    u64 eff_dq = (st->dq_us > st->jitter_us) ? (st->dq_us - st->jitter_us) : 0ULL;
    u64 eff_span = (rtt_max_us > base + st->jitter_us)
                       ? (rtt_max_us - base - st->jitter_us)
                       : 0ULL;
    u64 tgt_margin = (st->dq_target_us > st->jitter_us)
                         ? (st->dq_target_us - st->jitter_us)
                         : 0ULL;
    bool nearly_empty;

    if (!st->cfg.mode_switching)
        return;

    if (st->in_probe || st->slow_start || floor_shifted || st->last_ack_app_limited) {
        st->last_nearly_empty_us = now_us;
        return;
    }

    nearly_empty = (eff_dq <= max_t(u64, 2ULL * tgt_margin, 15000ULL)) ||
                   (eff_dq <= eff_span / 2ULL + 1000ULL);
    if (nearly_empty)
        st->last_nearly_empty_us = now_us;

    st->competitive = (now_us > st->last_nearly_empty_us) &&
                      ((now_us - st->last_nearly_empty_us) > 10ULL * st->srtt_us);
}

/*
 * Main per-ACK congestion control step.
 * Returns updated congestion window in packets.
 */
static inline u32 copa_v5_on_ack(struct copa_v5_state *st,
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
    u64 win_rtt_min_us, recent_min_us, standing_us, dq_us, srtt_eff, target_us;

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

    /* Immediate downward R0 update */
    if (st->base_rtt_us == 0ULL || rtt_sample_us < st->base_rtt_us) {
        if (st->base_rtt_us > 0ULL && rtt_sample_us + 3000ULL < st->base_rtt_us)
            st->anomaly_backoff = 0U;
        st->base_rtt_us = rtt_sample_us;
    }

    /* Idle pause handling: preserve learned (R0, j, mad) across short HTTP/2/app gaps */
    if (prev_time > 0ULL && now_us > prev_time &&
        (now_us - prev_time) >= max_t(u64, 4ULL * srtt_eff, 300000ULL)) {
        u64 gap_us = now_us - prev_time;

        st->in_probe = false;
        st->probe_pacing_bps = 0ULL;
        st->loaded_since_us = 0ULL;
        st->competitive = false;
        st->last_nearly_empty_us = now_us;
        st->dec_round_start_us = 0ULL;
        copa_v5_reset_k_bin(st);
        if (gap_us > 2000000ULL) {
            st->mad_q10 = (st->mad_q10 * 3ULL) >> 2;
            st->d_bar_q10 = div64_s64(st->d_bar_q10 * 3LL, 4LL);
            st->d_sq_q20 = (st->d_sq_q20 * 9ULL) >> 4;
        }
        if (st->last_ack_app_limited) {
            u64 decayed = st->peak_bdp_q10;
            if (gap_us > 1000000ULL)
                decayed = (decayed * 7ULL) / 10ULL;
            st->peak_bdp_q10 = decayed;
            if (decayed / 2ULL > st->cwnd_q10)
                st->cwnd_q10 = min_t(u64, max_t(u64, 10ULL << 10, decayed / 2ULL),
                                     (u64)COPA_V5_MAX_CWND_PKTS << 10);
            if (decayed == 0ULL || st->cwnd_q10 < (decayed * 3ULL) / 4ULL) {
                st->slow_start = true;
                st->ss_over_since_us = 0ULL;
                st->ss_over_acks = 0U;
            }
            copa_v5_reset_velocity(st);
        }
    }

    /* Track continuous loaded state (only app-limited or long idle resets it, not radio pauses) */
    if (app_limited) {
        st->loaded_since_us = 0ULL;
    } else {
        st->last_loaded_ack_us = now_us;
        if (st->loaded_since_us == 0ULL)
            st->loaded_since_us = now_us;
    }
    st->last_ack_app_limited = app_limited;

    /* Passive empty-pipe observer */
    copa_v5_observe_empty(st, now_us, rtt_sample_us,
                          low_flight && !st->in_probe && !st->competitive &&
                              srtt_us <= 4ULL * rtt_sample_us);

    /* Update RTT filters */
    win_rtt_min_us = copa_v5_mm_min(&st->win_rtt_min, COPA_V5_MIN_RTT_WIN_US, now_us, rtt_sample_us);
    recent_min_us = copa_v5_mm_min(&st->recent_rtt_min,
                                   clamp_t(u64, 8ULL * srtt_eff, 600000ULL, 1500000ULL),
                                   now_us, rtt_sample_us);
    standing_us = copa_v5_mm_min(&st->rtt_standing,
                                 clamp_t(u64, srtt_us / 2ULL, 2000ULL,
                                         max_t(u64, st->base_rtt_us, 40000ULL)),
                                 now_us, rtt_sample_us);
    copa_v5_mm_max(&st->rtt_max, max_t(u64, 4ULL * srtt_us, 40000ULL), now_us, rtt_sample_us);
    st->standing_us = standing_us;
    dq_us = (standing_us > st->base_rtt_us) ? (standing_us - st->base_rtt_us) : 0ULL;
    st->dq_us = dq_us;

    /* Downward-j self-correction: 4 full RTTs whose peak dq stays < 70% of j -> pull j down */
    if (!copa_v5_fixed_j(&st->cfg) && st->has_jitter && st->jitter_us > 0ULL && !st->in_probe) {
        if (st->j_round_start_us == 0ULL) {
            st->j_round_start_us = now_us;
            st->j_round_max_dq_us = dq_us;
        } else {
            if (dq_us > st->j_round_max_dq_us)
                st->j_round_max_dq_us = dq_us;
            if (now_us >= st->j_round_start_us + srtt_eff) {
                if (st->j_round_max_dq_us * 100ULL < st->jitter_us * 70ULL) {
                    st->low_j_sum_us += st->j_round_max_dq_us;
                    if (++st->low_j_streak >= 4U) {
                        u64 mean_low = div64_u64(st->low_j_sum_us, (u64)st->low_j_streak);
                        st->jitter_us = (st->jitter_us + mean_low) >> 1;
                        st->low_j_streak = 0U;
                        st->low_j_sum_us = 0ULL;
                    }
                } else {
                    st->low_j_streak = 0U;
                    st->low_j_sum_us = 0ULL;
                }
                st->j_round_start_us = now_us;
                st->j_round_max_dq_us = dq_us;
            }
        }
    }

    /* Delivery-rate tracking */
    if (rate_bps > 0ULL) {
        if (!app_limited || rate_bps > st->recent_deliv_bps)
            st->recent_deliv_bps = st->recent_deliv_bps
                                       ? (st->recent_deliv_bps + rate_bps) >> 1
                                       : rate_bps;
        if (!app_limited || rate_bps > st->bw_ewma_bps) {
            st->bw_ewma_bps = st->bw_ewma_bps
                                  ? (7ULL * st->bw_ewma_bps + rate_bps) >> 3
                                  : rate_bps;
            if (mss > 0U && st->base_rtt_us > 0ULL) {
                u64 bdp_q10 = div64_u64(
                    div64_u64(st->bw_ewma_bps * st->base_rtt_us, 1000000ULL) << 10, (u64)mss);
                if (bdp_q10 > st->peak_bdp_q10)
                    st->peak_bdp_q10 = bdp_q10;
            }
        }
    }

    target_us = copa_v5_compute_target_dq(st, mss);
    st->dq_target_us = target_us;

    /* ==================== PHASE: PROBE_RTT ==================== */
    if (st->in_probe) {
        u64 elapsed = (now_us > st->probe_start_us) ? (now_us - st->probe_start_us) : 0ULL;

        /* Adapt probe pacing down if link capacity drops during probe */
        if (!app_limited && rate_bps > 0ULL && elapsed >= srtt_eff / 2ULL &&
            st->recent_deliv_bps > 0ULL &&
            st->recent_deliv_bps < (st->probe_pacing_bps * 85ULL) / 100ULL &&
            st->recent_deliv_bps < st->probe_ref_bw_bps) {
            u64 min_rate = div64_u64((u64)COPA_V5_MIN_CWND_PKTS * (u64)mss * 1000000ULL, srtt_eff);
            st->probe_ref_bw_bps = st->recent_deliv_bps;
            st->probe_pacing_bps = max_t(u64, (st->probe_ref_bw_bps * 75ULL) / 100ULL, min_rate);
        }

        if (st->probe_min_rtt_us == 0ULL || rtt_sample_us < st->probe_min_rtt_us)
            st->probe_min_rtt_us = rtt_sample_us;
        if (st->probe_round_min_us == 0ULL || rtt_sample_us < st->probe_round_min_us)
            st->probe_round_min_us = rtt_sample_us;

        if (now_us >= st->probe_round_start_us + srtt_eff) {
            if (st->probe_round_min_us > 0ULL) {
                st->probe_rounds++;
                if (st->probe_first_round_min_us == 0ULL)
                    st->probe_first_round_min_us = st->probe_round_min_us;
                if (st->probe_prev_cum_min_us > 0ULL) {
                    u64 ctol = max_t(u64, 1000ULL, st->probe_min_rtt_us / 40ULL);
                    if (st->probe_min_rtt_us + ctol >= st->probe_prev_cum_min_us)
                        st->probe_no_drop_rounds++;
                    else
                        st->probe_no_drop_rounds = 0U;
                }
                st->probe_prev_cum_min_us = st->probe_min_rtt_us;
                if (st->probe_prev_round_min_us > 0ULL) {
                    u64 diff = (st->probe_prev_round_min_us > st->probe_round_min_us)
                                   ? (st->probe_prev_round_min_us - st->probe_round_min_us)
                                   : (st->probe_round_min_us - st->probe_prev_round_min_us);
                    u64 tol = max_t(u64, 1500ULL, st->probe_round_min_us / 25ULL);
                    if (diff <= tol)
                        st->probe_flat_rounds++;
                    else
                        st->probe_flat_rounds = 0U;
                }
                st->probe_prev_round_min_us = st->probe_round_min_us;
                st->probe_round_min_us = 0ULL;
            }
            st->probe_round_start_us = now_us;
        }

        if (st->probe_rounds >= 2U &&
            (st->probe_last_sample_us == 0ULL || now_us >= st->probe_last_sample_us + 2000ULL)) {
            u64 s = min_t(u64, dq_us, 1000000ULL) >> 4;
            st->probe_stand_sum_us += dq_us;
            st->probe_stand_sq_sum += s * s;
            st->probe_stand_cnt++;
            st->probe_last_sample_us = now_us;
        }

        if (now_us >= st->probe_deadline_us ||
            (elapsed >= 150000ULL && st->probe_rounds >= 3U && st->probe_stand_cnt >= 4U &&
             (st->probe_flat_rounds >= 2U ||
              standing_us <= st->base_rtt_us + st->jitter_us + max_t(u64, 1500ULL, st->base_rtt_us / 20ULL)))) {
            copa_v5_finish_probe_rtt(st, now_us);
        } else {
            u64 tgt_q10 = max_t(u64, (st->probe_saved_cwnd_q10 * 70ULL) / 100ULL,
                                (u64)COPA_V5_MIN_CWND_PKTS << 10);
            u64 frac = min_t(u64, div64_u64(elapsed * 1024ULL, srtt_eff), 1024ULL);
            st->cwnd_q10 = ((st->probe_saved_cwnd_q10 * (1024ULL - frac)) + (tgt_q10 * frac)) >> 10;
            st->cwnd_q10 = max_t(u64, st->cwnd_q10, (u64)COPA_V5_MIN_CWND_PKTS << 10);
            return (u32)(st->cwnd_q10 >> 10);
        }
    }

    /* Track 4 s sliding max cwnd */
    copa_v5_mm_max(&st->recent_cwnd_max, 4000000ULL, now_us, st->cwnd_q10);

    /* ==================== PROBE_RTT TRIGGERS (loaded flows only) ==================== */
    if (!app_limited && !low_flight && !st->slow_start && st->base_rtt_us > 0ULL &&
        st->loaded_since_us > 0ULL) {
        u64 pkt_us = copa_v5_pkt_us(st, mss);
        u64 shift_thresh = max_t(u64, max_t(u64, 5000ULL, (st->base_rtt_us * 15ULL) / 100ULL),
                                 3ULL * pkt_us);
        u64 gap = 3000000ULL << min_t(u8, st->anomaly_backoff, 3U);
        bool floor_shifted = (recent_min_us > st->base_rtt_us + shift_thresh);

        /* Trigger A: R0 handover upward shift */
        if (floor_shifted) {
            if (st->shift_since_us == 0ULL)
                st->shift_since_us = now_us;
            if (now_us >= st->shift_since_us + max_t(u64, 2ULL * srtt_eff, 200000ULL) &&
                (st->last_probe_us == 0ULL || now_us >= st->last_probe_us + gap)) {
                st->shift_since_us = 0ULL;
                st->competitive = false;
                copa_v5_start_probe_rtt(st, now_us, mss, true);
                return (u32)(st->cwnd_q10 >> 10);
            }
        } else {
            st->shift_since_us = 0ULL;
        }

        /* Trigger B: Unmeasured jitter j (initial excess dq or cwnd shrinkage with ongoing MD) */
        if (!copa_v5_fixed_j(&st->cfg)) {
            u64 rmax = copa_v5_mm_get(&st->recent_cwnd_max);
            bool init_jitter_check = (st->last_probe_us == 0ULL) &&
                                     (now_us >= st->loaded_since_us + max_t(u64, 3ULL * srtt_eff, 200000ULL));
            bool shrunk = init_jitter_check ||
                          ((rmax >= (8ULL << 10)) && (st->cwnd_q10 * 100ULL < rmax * 60ULL)) ||
                          (st->cwnd_q10 <= (6ULL << 10));
            bool held_by_dq = (dq_us > target_us) ||
                              (st->last_md_us > 0ULL && now_us <= st->last_md_us + 2ULL * srtt_eff);
            if (shrunk && held_by_dq) {
                if (st->shrunk_round_start_us == 0ULL)
                    st->shrunk_round_start_us = now_us;
                if (now_us >= st->shrunk_round_start_us + srtt_eff) {
                    st->shrunk_round_start_us = now_us;
                    if (++st->shrunk_rounds >= 2U &&
                        (st->last_probe_us == 0ULL || now_us >= st->last_probe_us + gap)) {
                        st->shrunk_rounds = 0U;
                        st->competitive = false;
                        copa_v5_start_probe_rtt(st, now_us, mss, true);
                        return (u32)(st->cwnd_q10 >> 10);
                    }
                }
            } else {
                st->shrunk_rounds = 0U;
                st->shrunk_round_start_us = 0ULL;
            }
        }

        /* Trigger C: Periodic 10 s R0 refresh when min_rtt has expired and flow is steady */
        if (!st->competitive &&
            now_us >= st->loaded_since_us + COPA_V5_PROBE_PERIOD_US &&
            (st->last_probe_us == 0ULL || now_us >= st->last_probe_us + COPA_V5_PROBE_PERIOD_US) &&
            win_rtt_min_us > st->base_rtt_us + max_t(u64, 1500ULL, st->base_rtt_us / 40ULL)) {
            copa_v5_start_probe_rtt(st, now_us, mss, false);
            return (u32)(st->cwnd_q10 >> 10);
        }
    }

    /* Optional delay-only competitive mode */
    copa_v5_update_mode(st, now_us, recent_min_us);

    /* ==================== Module 2: Feed 2-bin k estimator ==================== */
    if (!st->slow_start && !st->competitive && st->base_rtt_us > 0ULL &&
        now_us >= st->k_suppress_until_us) {
        u64 dt_nom = clamp_t(u64, st->base_rtt_us, 20000ULL, 100000ULL);
        if (app_limited || st->velocity >= 4U)
            st->bin_dirty = true;
        if (st->bin_start_us == 0ULL) {
            st->bin_start_us = now_us;
            st->bin_bytes = 0ULL;
            st->bin_dirty = app_limited || (st->velocity >= 4U);
            st->bin_min_dq_us = dq_us;
        } else {
            if (dq_us < st->bin_min_dq_us)
                st->bin_min_dq_us = dq_us;
            st->bin_bytes += (u64)acked_pkts * (u64)mss;
            if (now_us >= st->bin_start_us + dt_nom) {
                u64 dt = now_us - st->bin_start_us;
                u64 max_dt = max_t(u64, 4ULL * srtt_eff, 500000ULL);
                if (!st->bin_dirty && st->bin_bytes > 0ULL && dt > 0ULL && dt <= max_dt) {
                    u64 r_bps = div64_u64(st->bin_bytes * 1000000ULL, dt);
                    u64 ref = st->has_pair ? st->prev_r_bps : st->prev_block_bps;
                    bool starved = (st->bin_min_dq_us <= st->jitter_us + 1000ULL) &&
                                   (ref > 0ULL) && (r_bps * 100ULL < ref * 90ULL);
                    if (!starved)
                        copa_v5_feed_k_bin(st, r_bps, dt, mss);
                    else
                        st->has_pair = false;
                } else {
                    st->has_pair = false;
                }
                st->bin_start_us = now_us;
                st->bin_bytes = 0ULL;
                st->bin_dirty = app_limited || (st->velocity >= 4U);
                st->bin_min_dq_us = dq_us;
            }
        }
    }

    /* Refresh target after any k update */
    target_us = copa_v5_compute_target_dq(st, mss);
    st->dq_target_us = target_us;

    /* ==================== Module 1: Single-loop Direct-Delay AIMD ==================== */
    if (st->competitive) {
        u64 bloat_ceil = max_t(u64, 3ULL * st->base_rtt_us, 90000ULL);
        if (dq_us > bloat_ceil) {
            u64 excess = dq_us - bloat_ceil;
            u64 dec_q10 = div64_u64(((u64)acked_pkts << 10) * excess,
                                    max_t(u64, st->base_rtt_us + dq_us, 1000ULL) * 2ULL);
            st->cwnd_q10 = (st->cwnd_q10 > dec_q10) ? (st->cwnd_q10 - dec_q10)
                                                    : ((u64)COPA_V5_MIN_CWND_PKTS << 10);
        } else if (!app_limited) {
            st->cwnd_q10 += div64_u64((u64)acked_pkts << 20, max_t(u64, st->cwnd_q10, 1024ULL));
        }
        st->cwnd_q10 = clamp_t(u64, st->cwnd_q10,
                               (u64)COPA_V5_MIN_CWND_PKTS << 10,
                               (u64)COPA_V5_MAX_CWND_PKTS << 10);
        return (u32)(st->cwnd_q10 >> 10);
    }

    /* App-limited guard: don't grow cwnd artificially, and don't shrink on benign noise */
    if (app_limited) {
        if (low_flight || dq_us <= max_t(u64, target_us, st->jitter_us + 2000ULL))
            return (u32)(st->cwnd_q10 >> 10);
    }

    if (dq_us <= target_us) {
        st->ss_over_since_us = 0ULL;
        st->ss_over_acks = 0U;
        st->dec_round_start_us = 0ULL;

        if (st->slow_start) {
            st->cwnd_q10 += (u64)acked_pkts << 10;
        } else {
            /* Velocity ramp after 2 consecutive AI RTTs (fast fade/BDP recovery; stays 1 at steady eq) */
            if (st->vel_round_start_us == 0ULL) {
                st->vel_round_start_us = now_us;
            } else if (now_us >= st->vel_round_start_us + srtt_eff) {
                st->vel_round_start_us = now_us;
                if (++st->up_rtts >= 2U) {
                    u64 cap = max_t(u64, (st->cwnd_q10 >> 12), 1ULL); /* <= cwnd / 4 */
                    if ((u64)st->velocity < cap && st->velocity < (1U << 20))
                        st->velocity <<= 1;
                }
            }
            /* AI: +v pkts/RTT distributed per ACK */
            st->cwnd_q10 += div64_u64(((u64)acked_pkts * (u64)st->velocity) << 20,
                                      max_t(u64, st->cwnd_q10, 1024ULL));
        }
    } else {
        if (st->slow_start) {
            u64 clear_q = max_t(u64, target_us * 2ULL, st->jitter_us + 4000ULL);
            if (st->ss_over_since_us == 0ULL)
                st->ss_over_since_us = now_us;
            st->ss_over_acks++;
            if (dq_us < clear_q) {
                if (now_us < st->ss_over_since_us + max_t(u64, srtt_us, 20000ULL))
                    return (u32)(st->cwnd_q10 >> 10);
            } else {
                if (st->ss_over_acks < 2U ||
                    now_us < st->ss_over_since_us + min_t(u64, srtt_us / 4ULL, 25000ULL))
                    return (u32)(st->cwnd_q10 >> 10);
            }
            st->slow_start = false;
            st->ss_over_since_us = 0ULL;
            st->ss_over_acks = 0U;
            copa_v5_reset_velocity(st);
        }

        /*
         * Debounce sub-burst ACK-aggregation spikes (e.g. 1-2 ms reverse ACK flush trains where
         * dq jumps briefly then immediately resets to 0 on the tail ACK of the same burst).
         * Real queue congestion persists well beyond clamp(srtt/4, 2 ms, 10 ms).
         */
        if (st->ss_over_since_us == 0ULL)
            st->ss_over_since_us = now_us;
        if (now_us < st->ss_over_since_us + clamp_t(u64, srtt_us >> 2, 2000ULL, 10000ULL))
            return (u32)(st->cwnd_q10 >> 10);

        /*
         * Smooth per-ACK physical drain MD proportional to acked_pkts:
         *   dW = -0.75 * (dq - target) / (R0 + dq) * acked_pkts
         * Protected by two clean floors:
         *   1) non-queue BDP floor = deliv_bw * (R0 + j + w_opt) (prevents double-cutting
         *      leftover queue below true pipe BDP on wired/jitter links);
         *   2) at most 0.5x total reduction per SRTT.
         * Because dW scales with acked_pkts (not cwnd), short HTTP/2 bursts and brief
         * ACK-aggregation spikes only nudge cwnd gently instead of slashing it by 50%.
         */
        copa_v5_reset_velocity(st);
        {
            u64 excess = dq_us - target_us;
            u64 rtt_tot = max_t(u64, st->base_rtt_us + dq_us, 1000ULL);
            u64 dec_q10 = div64_u64((((u64)acked_pkts << 10) * excess * 3ULL), rtt_tot * 4ULL);
            u64 deliv_bw = st->recent_deliv_bps;
            u64 floor_q10 = (u64)COPA_V5_MIN_CWND_PKTS << 10;

            if (st->dec_round_start_us == 0ULL || now_us >= st->dec_round_start_us + srtt_eff) {
                st->dec_round_start_us = now_us;
                st->dec_round_floor_q10 = max_t(u64, st->cwnd_q10 >> 1, floor_q10);
            }
            if (st->dec_round_floor_q10 > floor_q10)
                floor_q10 = st->dec_round_floor_q10;

            if (st->bw_ewma_bps > 0ULL && (deliv_bw == 0ULL || st->bw_ewma_bps < deliv_bw))
                deliv_bw = st->bw_ewma_bps;
            if (deliv_bw > 0ULL && mss > 0U && !app_limited) {
                u64 base_pipe_us = st->base_rtt_us + st->jitter_us + st->w_opt_us;
                u64 bdp_bytes = div64_u64(deliv_bw * base_pipe_us, 1000000ULL);
                u64 goal_bw = div64_u64(bdp_bytes << 10, (u64)mss);
                if (goal_bw > floor_q10)
                    floor_q10 = goal_bw;
            }

            if (st->cwnd_q10 > floor_q10) {
                u64 next_q10 = (st->cwnd_q10 > dec_q10) ? (st->cwnd_q10 - dec_q10) : floor_q10;
                if (next_q10 < floor_q10)
                    next_q10 = floor_q10;
                st->cwnd_q10 = next_q10;
            }
            st->last_md_us = now_us;
        }
    }

    st->cwnd_q10 = clamp_t(u64, st->cwnd_q10,
                           (u64)COPA_V5_MIN_CWND_PKTS << 10,
                           (u64)COPA_V5_MAX_CWND_PKTS << 10);
    return (u32)(st->cwnd_q10 >> 10);
}

#endif /* COPA_AUTO_V5_H */
