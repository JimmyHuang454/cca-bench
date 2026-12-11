/*
 * Unit tests for Copa-Auto v5:
 *   - Default-mode loss insensitivity & nc vs competitive mode switching
 *   - Zero-array 2-bin L1 MAD k estimator (D/D/1, linear ramp, ACK-agg, step drop, fading)
 *   - Clean wired D/D/1 low queueing delay
 *   - Starlink high-jitter unstarvation & fast recovery
 *   - Fast 10x bandwidth step drop & rebound (no outer-loop lag)
 *   - Multi-flow AIMD fairness convergence
 *   - Handover R0 upward shift & cap-drop no-false-lift
 *   - Delayed-ACK bias subtraction in PROBE_RTT
 *   - Slow-start single-spike debounce
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "copa_auto_v5.h"

static void test_loss_insensitivity_and_nc_flag(void)
{
    struct copa_v5_state st;
    struct copa_v5_cfg cfg_nc = { .mode_switching = false, .jitter_us = 2000, .theta_milli = 500 };

    copa_v5_init(&st, cfg_nc, 1000000ULL, 80U);
    st.slow_start = false;
    st.base_rtt_us = 40000ULL;
    st.srtt_us = 42000ULL;
    st.dq_target_us = 5000ULL;

    u64 before_cwnd = st.cwnd_q10;
    for (int i = 0; i < 50; i++)
        copa_v5_on_loss(&st, 1000000ULL + (u64)i * 50000ULL, false);
    assert(st.cwnd_q10 == before_cwnd);
    assert(!st.competitive);

    /* Even with sustained high queue, -nc MUST NEVER enter competitive mode */
    u64 t = 1000000ULL;
    for (int i = 0; i < 200; i++) {
        t += 10000ULL;
        copa_v5_on_ack(&st, t, 120000ULL, 120000ULL, 2U, 1448U, 5000000ULL, false, false);
    }
    assert(!st.competitive);

    /* With mode_switching=true (copa-auto-v5), sustained CUBIC-like queue enters competitive */
    struct copa_v5_cfg cfg_sw = { .mode_switching = true, .jitter_us = 0, .theta_milli = 500 };
    copa_v5_init(&st, cfg_sw, 1000000ULL, 80U);
    st.slow_start = false;
    st.base_rtt_us = 40000ULL;
    st.srtt_us = 80000ULL;
    st.last_probe_us = 1000000ULL; /* handover already checked */
    t = 1000000ULL;
    for (int i = 0; i < 150; i++) {
        t += 10000ULL;
        /* Persistent buffer-filling competitor: RTT stays 90..115 ms, never drains near 40 ms */
        u64 rtt = 90000ULL + (u64)(i % 6) * 5000ULL;
        copa_v5_on_ack(&st, t, rtt, 80000ULL, 2U, 1448U, 5000000ULL, false, false);
    }
    assert(st.competitive);
    u64 comp_before = st.cwnd_q10;
    copa_v5_on_loss(&st, t + 100000ULL, false);
    assert(st.cwnd_q10 < comp_before);
    printf("PASS test_loss_insensitivity_and_nc_flag\n");
}

static void test_k_estimator_cases(void)
{
    /* (a) Constant D/D/1 -> k == 0 */
    {
        struct copa_v5_state st;
        struct copa_v5_cfg cfg = { false, 0, 500 };
        copa_v5_init(&st, cfg, 0ULL, 40U);
        st.base_rtt_us = 40000ULL;
        st.bw_ewma_bps = 6250000ULL;
        for (int i = 0; i < 30; i++)
            copa_v5_feed_k_bin(&st, 6250000ULL, 40000ULL, 1448U);
        assert(st.k_us == 0ULL && st.w_opt_us == 0ULL);
    }

    /* (b) Alternating ACK-agg / TDD noise (6 MB/s, 3 MB/s) -> 2-bin average kills it to 0 */
    {
        struct copa_v5_state st;
        struct copa_v5_cfg cfg = { false, 0, 500 };
        copa_v5_init(&st, cfg, 0ULL, 40U);
        st.base_rtt_us = 40000ULL;
        st.bw_ewma_bps = 4500000ULL;
        for (int i = 0; i < 30; i++)
            copa_v5_feed_k_bin(&st, (i % 2 == 0) ? 6000000ULL : 3000000ULL, 40000ULL, 1448U);
        assert(st.k_us == 0ULL && st.w_opt_us == 0ULL);
    }

    /* (c) Smooth linear ramp (40 -> 80 Mbps over 16 bins) -> d_bar kills ramp without OLS */
    {
        struct copa_v5_state st;
        struct copa_v5_cfg cfg = { false, 0, 500 };
        copa_v5_init(&st, cfg, 0ULL, 40U);
        st.base_rtt_us = 40000ULL;
        st.bw_ewma_bps = 7500000ULL;
        for (int i = 0; i < 40; i++)
            copa_v5_feed_k_bin(&st, 5000000ULL + (u64)i * 250000ULL, 40000ULL, 1448U);
        assert(st.k_us <= 100ULL);
    }

    /* (d) Wi-Fi single step drop (60 -> 24 Mbps on 8 ms RTT): L1 MAD resists explosion & decays */
    {
        struct copa_v5_state st;
        struct copa_v5_cfg cfg = { false, 0, 500 };
        copa_v5_init(&st, cfg, 0ULL, 40U);
        st.base_rtt_us = 8000ULL;
        st.bw_ewma_bps = 7500000ULL;
        for (int i = 0; i < 12; i++)
            copa_v5_feed_k_bin(&st, 7500000ULL, 20000ULL, 1448U);
        assert(st.k_us == 0ULL);
        /* Step drop to 3 MB/s (24 Mbps): stays tiny and decays back to 0 within ~600 ms */
        u64 peak_w = 0ULL;
        for (int i = 0; i < 30; i++) {
            copa_v5_feed_k_bin(&st, 3000000ULL, 20000ULL, 1448U);
            if (st.w_opt_us > peak_w)
                peak_w = st.w_opt_us;
        }
        assert(peak_w <= 1500ULL); /* peak <= 1.5 ms even at instant of 2.5x step drop */
        assert(st.w_opt_us == 0ULL); /* decayed back to 0 */
    }

    /* (e) White fading noise: CV^2 = 0.25, dt = 40 ms -> true k = 5000 us */
    {
        struct copa_v5_state st;
        struct copa_v5_cfg cfg = { false, 0, 500 };
        unsigned int seed = 424242U;
        copa_v5_init(&st, cfg, 0ULL, 40U);
        st.base_rtt_us = 40000ULL;
        st.bw_ewma_bps = 5000000ULL;
        u64 k_sum = 0ULL;
        int trials = 0;
        for (int i = 0; i < 200; i++) {
            seed = seed * 1103515245U + 12345U;
            double u = (((seed >> 16) & 0x7fff) / 32768.0) * 2.0 - 1.0;
            double r = 5000000.0 * (1.0 + 0.866 * u);
            if (r < 500000.0)
                r = 500000.0;
            copa_v5_feed_k_bin(&st, (u64)r, 40000ULL, 1448U);
            if (i >= 60 && (i % 2 == 1)) {
                k_sum += st.k_us;
                trials++;
            }
        }
        u64 k_avg = k_sum / (u64)trials;
        assert(k_avg >= 3000ULL && k_avg <= 7500ULL);

        /* (f) Non-Gaussian bimodal square-wave fading (CV^2 = 0.25, dt = 40 ms -> true k = 5000 us) */
        copa_v5_init(&st, cfg, 0ULL, 40U);
        st.base_rtt_us = 40000ULL;
        st.bw_ewma_bps = 5000000ULL;
        u64 k_sq_sum = 0ULL;
        int sq_trials = 0;
        for (int i = 0; i < 200; i++) {
            seed = seed * 1103515245U + 12345U;
            double sign = ((seed >> 16) & 1U) ? 1.0 : -1.0;
            double r = 5000000.0 * (1.0 + 0.5 * sign);
            copa_v5_feed_k_bin(&st, (u64)r, 40000ULL, 1448U);
            if (i >= 60 && (i % 2 == 1)) {
                k_sq_sum += st.k_us;
                sq_trials++;
            }
        }
        u64 k_sq_avg = k_sq_sum / (u64)sq_trials;
        assert(k_sq_avg >= 3000ULL && k_sq_avg <= 7500ULL);

        /* (g) Heavy-tailed Laplace fading (CV^2 = 0.25, dt = 40 ms -> true k = 5000 us) */
        copa_v5_init(&st, cfg, 0ULL, 40U);
        st.base_rtt_us = 40000ULL;
        st.bw_ewma_bps = 5000000ULL;
        u64 k_lap_sum = 0ULL;
        int lap_trials = 0;
        for (int i = 0; i < 240; i++) {
            seed = seed * 1103515245U + 12345U;
            double u1 = (((seed >> 16) & 0x7fff) + 0.5) / 32768.0;
            seed = seed * 1103515245U + 12345U;
            double sgn = ((seed >> 16) & 1U) ? 1.0 : -1.0;
            /* Laplace(0, b) has var = 2*b^2; b = 0.5/sqrt(2) = 0.35355 -> var = 0.25 */
            double z = -0.353553 * log(u1) * sgn;
            if (z < -0.9)
                z = -0.9;
            if (z > 2.5)
                z = 2.5;
            double r = 5000000.0 * (1.0 + z);
            copa_v5_feed_k_bin(&st, (u64)r, 40000ULL, 1448U);
            if (i >= 60 && (i % 2 == 1)) {
                k_lap_sum += st.k_us;
                lap_trials++;
            }
        }
        u64 k_lap_avg = k_lap_sum / (u64)lap_trials;
        assert(k_lap_avg >= 2500ULL && k_lap_avg <= 8000ULL);

        /* (h) Single step drop followed immediately by tiny +/-3% noise -> stays deadzoned near 0 */
        copa_v5_init(&st, cfg, 0ULL, 40U);
        st.base_rtt_us = 20000ULL;
        st.bw_ewma_bps = 7500000ULL;
        for (int i = 0; i < 10; i++)
            copa_v5_feed_k_bin(&st, 7500000ULL, 20000ULL, 1448U);
        u64 peak_step_noise_k = 0ULL;
        for (int i = 0; i < 24; i++) {
            u64 jitter = (i % 4 < 2) ? 90000ULL : 0ULL; /* +3% block-level micro-noise */
            copa_v5_feed_k_bin(&st, 3000000ULL + jitter, 20000ULL, 1448U);
            if (st.k_us > peak_step_noise_k)
                peak_step_noise_k = st.k_us;
        }
        assert(peak_step_noise_k <= 200ULL);

        printf("PASS test_k_estimator_cases (unif=%llu bimodal=%llu laplace=%llu step+noise_peak=%llu us)\n",
               (unsigned long long)k_avg, (unsigned long long)k_sq_avg,
               (unsigned long long)k_lap_avg, (unsigned long long)peak_step_noise_k);
    }
}

static void test_dd1_wired_low_delay(void)
{
    struct copa_v5_state st;
    struct copa_v5_cfg cfg = { true, -1, 500 };
    copa_v5_init(&st, cfg, 100000ULL, 10U);

    u64 t_us = 100000ULL;
    u64 link_bps = 6250000ULL; /* 50 Mbps */
    u32 mss = 1448U;
    double q_bytes = 0.0;
    double pipe[20];
    for (int i = 0; i < 20; i++)
        pipe[i] = 360000.0;

    u64 q_sum = 0ULL, q_cnt = 0ULL;
    double deliv_sum = 0.0;
    for (int step = 0; step < 5000; step++) {
        t_us += 2000ULL;
        u64 pace = copa_v5_pacing_rate_bps(&st, mss);
        u64 cwnd_pkts = st.cwnd_q10 >> 10;
        u64 cur_q_us = (u64)(q_bytes * 1e6 / (double)link_bps);
        u64 cwnd_rate = (cwnd_pkts * mss * 1000000ULL) / (40000ULL + cur_q_us);
        double send_now = (double)((pace > 0ULL && pace < cwnd_rate) ? pace : cwnd_rate);
        double arr = pipe[step % 20];
        pipe[step % 20] = send_now;
        q_bytes += (arr - (double)link_bps) * 0.002;
        if (q_bytes < 0.0)
            q_bytes = 0.0;
        double deliv = (q_bytes > 0.0) ? (double)link_bps : (arr < link_bps ? arr : (double)link_bps);
        u64 q_us = (u64)(q_bytes * 1e6 / (double)link_bps);
        u32 acked = (u32)(deliv * 0.002 / (double)mss + 0.5);
        if (acked < 1U)
            acked = 1U;
        copa_v5_on_ack(&st, t_us, 40000ULL + q_us, 40000ULL + q_us, acked, mss, (u64)deliv, false, false);
        if (step >= 1000) {
            q_sum += q_us;
            q_cnt++;
            deliv_sum += deliv;
        }
    }
    double util = (deliv_sum / (double)q_cnt) / (double)link_bps;
    double avg_q_ms = (double)q_sum / (double)q_cnt / 1000.0;
    assert(util >= 0.94);
    assert(avg_q_ms <= 3.0);
    assert(st.k_us == 0ULL);
    printf("PASS test_dd1_wired_low_delay (util=%.3f avg_q=%.2f ms)\n", util, avg_q_ms);
}

static void test_starlink_jitter_unstarvation(void)
{
    struct copa_v5_state st;
    struct copa_v5_cfg cfg = { false, -1, 500 };
    copa_v5_init(&st, cfg, 100000ULL, 10U);

    u64 t_us = 100000ULL;
    u64 link_bps = 4250000ULL; /* 34 Mbps */
    u32 mss = 1448U;
    double q_bytes = 0.0;
    double pipe[10];
    for (int i = 0; i < 10; i++)
        pipe[i] = 500000.0;

    double deliv_sum = 0.0;
    int deliv_cnt = 0;
    for (int step = 0; step < 5000; step++) {
        t_us += 2000ULL;
        u64 pace = copa_v5_pacing_rate_bps(&st, mss);
        u64 cwnd_pkts = st.cwnd_q10 >> 10;
        u64 cwnd_rate = (cwnd_pkts * mss * 1000000ULL) / 27000ULL;
        double send_now = (double)((pace > 0ULL && pace < cwnd_rate) ? pace : cwnd_rate);
        if (send_now > 15000000.0)
            send_now = 15000000.0;
        double arr = pipe[step % 10];
        pipe[step % 10] = send_now;

        q_bytes += (arr - (double)link_bps) * 0.002;
        if (q_bytes < 0.0)
            q_bytes = 0.0;
        if (q_bytes > 500000.0)
            q_bytes = 500000.0;
        double deliv = (q_bytes > 0.0) ? (double)link_bps : (arr < link_bps ? arr : (double)link_bps);
        u64 q_us = (u64)(q_bytes * 1e6 / (double)link_bps);
        u64 jit = (step % 12 == 0) ? 0ULL : 7000ULL;
        copa_v5_on_ack(&st, t_us, 20000ULL + jit + q_us, 27000ULL, 2U, mss, (u64)deliv, false, false);
        if (step >= 1500) {
            deliv_sum += deliv;
            deliv_cnt++;
        }
    }
    double util = (deliv_sum / (double)deliv_cnt) / (double)link_bps;
    assert(st.has_jitter);
    assert(st.jitter_us >= 2000ULL && st.jitter_us <= 10000ULL);
    assert(util >= 0.85);
    printf("PASS test_starlink_jitter_unstarvation (j=%llu util=%.3f cwnd=%llu)\n",
           (unsigned long long)st.jitter_us, util, (unsigned long long)(st.cwnd_q10 >> 10));
}

static void test_10x_bandwidth_step_drop_and_rebound(void)
{
    struct copa_v5_state st;
    struct copa_v5_cfg cfg = { false, 0, 500 };
    copa_v5_init(&st, cfg, 100000ULL, 10U);

    u64 t_us = 100000ULL;
    u32 mss = 1448U;
    double q_bytes = 0.0;
    double pipe[10];
    for (int i = 0; i < 10; i++)
        pipe[i] = 1000000.0;

    /* Phase 1: 480 Mbps (60 MB/s), R0 = 20 ms -> BDP ~ 830 pkts */
    for (int step = 0; step < 1000; step++) {
        t_us += 2000ULL;
        u64 link_bps = 60000000ULL;
        u64 cwnd_pkts = st.cwnd_q10 >> 10;
        u64 cwnd_rate = (cwnd_pkts * mss * 1000000ULL) / (20000ULL + (u64)(q_bytes * 1e6 / link_bps));
        double arr = pipe[step % 10];
        pipe[step % 10] = (double)cwnd_rate;
        q_bytes += (arr - (double)link_bps) * 0.002;
        if (q_bytes < 0.0) q_bytes = 0.0;
        double deliv = (q_bytes > 0.0) ? (double)link_bps : (arr < link_bps ? arr : (double)link_bps);
        u64 q_us = (u64)(q_bytes * 1e6 / (double)link_bps);
        u32 acked = (u32)(deliv * 0.002 / mss);
        if (acked < 1U) acked = 1U;
        copa_v5_on_ack(&st, t_us, 20000ULL + q_us, 20000ULL + q_us, acked, mss, (u64)deliv, false, false);
    }
    u64 cwnd_hi = st.cwnd_q10 >> 10;
    assert(cwnd_hi >= 700ULL);

    /* Phase 2: Sudden 10x drop to 48 Mbps (6 MB/s) -> must drain within 10 RTTs (200 ms) */
    for (int step = 0; step < 250; step++) {
        t_us += 2000ULL;
        u64 link_bps = 6000000ULL;
        u64 cwnd_pkts = st.cwnd_q10 >> 10;
        u64 cwnd_rate = (cwnd_pkts * mss * 1000000ULL) / (20000ULL + (u64)(q_bytes * 1e6 / link_bps));
        double arr = pipe[step % 10];
        pipe[step % 10] = (double)cwnd_rate;
        q_bytes += (arr - (double)link_bps) * 0.002;
        if (q_bytes < 0.0) q_bytes = 0.0;
        double deliv = (q_bytes > 0.0) ? (double)link_bps : (arr < link_bps ? arr : (double)link_bps);
        u64 q_us = (u64)(q_bytes * 1e6 / (double)link_bps);
        u32 acked = (u32)(deliv * 0.002 / mss);
        if (acked < 1U) acked = 1U;
        copa_v5_on_ack(&st, t_us, 20000ULL + q_us, 20000ULL + q_us, acked, mss, (u64)deliv, false, false);
    }
    u64 cwnd_lo = st.cwnd_q10 >> 10;
    assert(cwnd_lo <= 140ULL && cwnd_lo >= 55ULL);

    /* Phase 3: Rebound back to 480 Mbps -> velocity ramp must recover within 30 RTTs (600 ms) */
    for (int step = 0; step < 350; step++) {
        t_us += 2000ULL;
        u64 link_bps = 60000000ULL;
        u64 cwnd_pkts = st.cwnd_q10 >> 10;
        u64 cwnd_rate = (cwnd_pkts * mss * 1000000ULL) / (20000ULL + (u64)(q_bytes * 1e6 / link_bps));
        double arr = pipe[step % 10];
        pipe[step % 10] = (double)cwnd_rate;
        q_bytes += (arr - (double)link_bps) * 0.002;
        if (q_bytes < 0.0) q_bytes = 0.0;
        double deliv = (q_bytes > 0.0) ? (double)link_bps : (arr < link_bps ? arr : (double)link_bps);
        u64 q_us = (u64)(q_bytes * 1e6 / (double)link_bps);
        u32 acked = (u32)(deliv * 0.002 / mss);
        if (acked < 1U) acked = 1U;
        copa_v5_on_ack(&st, t_us, 20000ULL + q_us, 20000ULL + q_us, acked, mss, (u64)deliv, false, false);
    }
    u64 cwnd_rebound = st.cwnd_q10 >> 10;
    assert(cwnd_rebound >= 650ULL);
    printf("PASS test_10x_bandwidth_step_drop_and_rebound (hi=%llu lo=%llu rebound=%llu)\n",
           (unsigned long long)cwnd_hi,
           (unsigned long long)cwnd_lo,
           (unsigned long long)cwnd_rebound);
}

static void test_two_flow_fairness(void)
{
    struct copa_v5_state f1, f2;
    struct copa_v5_cfg cfg = { false, 0, 500 };
    copa_v5_init(&f1, cfg, 100000ULL, 120U);
    copa_v5_init(&f2, cfg, 100000ULL, 10U);
    f1.slow_start = false;
    f2.slow_start = false;
    f1.base_rtt_us = 40000ULL;
    f2.base_rtt_us = 40000ULL;

    u64 t_us = 100000ULL;
    u64 link_bps = 6250000ULL; /* 50 Mbps -> total BDP ~ 172 pkts */
    u32 mss = 1448U;
    double q_bytes = 0.0;
    double acc1 = 0.0, acc2 = 0.0;

    for (int step = 0; step < 6000; step++) {
        t_us += 2000ULL;
        u64 rtt = 40000ULL + (u64)(q_bytes * 1e6 / (double)link_bps);
        double w1 = (double)(f1.cwnd_q10 >> 10);
        double w2 = (double)(f2.cwnd_q10 >> 10);
        double r1 = w1 * mss * 1e6 / (double)rtt;
        double r2 = w2 * mss * 1e6 / (double)rtt;
        double tot = r1 + r2;
        q_bytes += (tot - (double)link_bps) * 0.002;
        if (q_bytes < 0.0) q_bytes = 0.0;
        double deliv = (q_bytes > 0.0) ? (double)link_bps : (tot < link_bps ? tot : (double)link_bps);
        double d1 = deliv * (r1 / (tot + 1.0));
        double d2 = deliv * (r2 / (tot + 1.0));
        acc1 += d1 * 0.002;
        acc2 += d2 * 0.002;
        u32 a1 = (u32)(acc1 / mss);
        u32 a2 = (u32)(acc2 / mss);
        acc1 -= (double)a1 * mss;
        acc2 -= (double)a2 * mss;
        if (a1 > 0U)
            copa_v5_on_ack(&f1, t_us, rtt, rtt, a1, mss, (u64)d1, false, false);
        if (a2 > 0U)
            copa_v5_on_ack(&f2, t_us, rtt, rtt, a2, mss, (u64)d2, false, false);
    }
    double w1 = (double)(f1.cwnd_q10 >> 10);
    double w2 = (double)(f2.cwnd_q10 >> 10);
    double jain = (w1 + w2) * (w1 + w2) / (2.0 * (w1 * w1 + w2 * w2));
    assert(jain >= 0.98);
    printf("PASS test_two_flow_fairness (w1=%.0f w2=%.0f jain=%.4f)\n", w1, w2, jain);
}

static void test_handover_and_cap_drop_safety(void)
{
    /* (a) Handover R0 jump 30 -> 80 ms */
    {
        struct copa_v5_state st;
        struct copa_v5_cfg cfg = { true, -1, 500 };
        copa_v5_init(&st, cfg, 100000ULL, 20U);
        u64 t_us = 100000ULL;
        for (int i = 0; i < 400; i++) {
            t_us += 4000ULL;
            copa_v5_on_ack(&st, t_us, 30000ULL, 30000ULL, 2U, 1448U, 5000000ULL, false, false);
        }
        assert(st.base_rtt_us == 30000ULL);
        for (int i = 0; i < 1500; i++) {
            t_us += 4000ULL;
            copa_v5_on_ack(&st, t_us, 80000ULL, 80000ULL, 2U, 1448U, 5000000ULL, false, false);
        }
        assert(st.base_rtt_us >= 75000ULL && st.base_rtt_us <= 85000ULL);
        printf("PASS test_handover_jump (new base=%llu us)\n", (unsigned long long)st.base_rtt_us);
    }

    /* (b) Simultaneous cap drop with growing queue MUST NOT lift R0 */
    {
        struct copa_v5_state st;
        struct copa_v5_cfg cfg = { true, -1, 500 };
        copa_v5_init(&st, cfg, 490000ULL, 40U);
        st.slow_start = false;
        st.base_rtt_us = 20000ULL;
        st.srtt_us = 22000ULL;
        st.bw_ewma_bps = 5000000ULL;
        st.recent_deliv_bps = 5000000ULL;
        copa_v5_start_probe_rtt(&st, 500000ULL, 1448U, true);
        u64 t_us = 500000ULL;
        for (int i = 0; i < 180 && st.in_probe; i++) {
            t_us += 6000ULL;
            u64 rtt = 42000ULL + (u64)i * 400ULL;
            copa_v5_on_ack(&st, t_us, rtt, 50000ULL, 2U, 1448U, 1500000ULL, false, false);
        }
        assert(!st.in_probe);
        assert(st.base_rtt_us == 20000ULL);
        printf("PASS test_cap_drop_no_false_r0_lift\n");
    }

    /* (c) Delayed-ACK bias subtraction during slow-link PROBE_RTT */
    {
        struct copa_v5_state st;
        struct copa_v5_cfg cfg = { true, -1, 500 };
        copa_v5_init(&st, cfg, 100000ULL, 20U);
        st.slow_start = false;
        st.base_rtt_us = 100000ULL;
        st.standing_us = 100000ULL;
        st.srtt_us = 100000ULL;
        st.bw_ewma_bps = 200000ULL;
        st.recent_deliv_bps = 200000ULL;
        copa_v5_start_probe_rtt(&st, 200000ULL, 1448U, false);
        u64 t_us = 200000ULL;
        for (int i = 0; i < 60 && st.in_probe; i++) {
            t_us += 20000ULL;
            copa_v5_on_ack(&st, t_us, 110000ULL, 105000ULL, 2U, 1448U, 140000ULL, false, false);
        }
        assert(!st.in_probe);
        assert(st.has_jitter);
        assert(st.jitter_us <= 500ULL);
        printf("PASS test_probe_delack_subtraction (j=%llu us)\n", (unsigned long long)st.jitter_us);
    }
}

static void test_slow_start_single_spike_debounce(void)
{
    struct copa_v5_state st;
    struct copa_v5_cfg cfg = { true, -1, 500 };
    copa_v5_init(&st, cfg, 100000ULL, 10U);
    copa_v5_on_ack(&st, 100000ULL, 102000ULL, 102000ULL, 1U, 1448U, 1000000ULL, false, false);
    assert(st.slow_start);

    copa_v5_on_ack(&st, 160000ULL, 204000ULL, 102000ULL, 1U, 1448U, 1000000ULL, false, false);
    assert(st.slow_start);
    copa_v5_on_ack(&st, 165000ULL, 102000ULL, 102000ULL, 1U, 1448U, 1000000ULL, false, false);
    assert(st.slow_start);

    copa_v5_on_ack(&st, 230000ULL, 204000ULL, 102000ULL, 1U, 1448U, 1000000ULL, false, false);
    assert(st.slow_start);
    copa_v5_on_ack(&st, 256000ULL, 204000ULL, 102000ULL, 1U, 1448U, 1000000ULL, false, false);
    assert(!st.slow_start);
    printf("PASS test_slow_start_single_spike_debounce\n");
}

int main(void)
{
    test_loss_insensitivity_and_nc_flag();
    test_k_estimator_cases();
    test_dd1_wired_low_delay();
    test_starlink_jitter_unstarvation();
    test_10x_bandwidth_step_drop_and_rebound();
    test_two_flow_fairness();
    test_handover_and_cap_drop_safety();
    test_slow_start_single_spike_debounce();
    printf("ALL v5 tests PASSED!\n");
    return 0;
}
