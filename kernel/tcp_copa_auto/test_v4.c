/*
 * Unit tests for Copa-Auto v4: multi-scale detrended delivery-rate dispersion,
 * two-stage PROBE_EMPTY, Prop. 5/6 unstarvation, loss insensitivity, and handover.
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "copa_auto_v4.h"

static void test_loss_insensitivity(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = {
        .mode_switching = true,
        .jitter_us = 2000,
        .theta_milli = 500,
        .init_delta_q20 = COPA_V4_DELTA_INIT_Q20,
    };
    copa_v4_init(&st, cfg, NULL, 1000000ULL, 20U);
    st.slow_start = false;
    st.dq_target_us = 8000ULL;
    st.delta_run_q20 = 104858U; /* 0.10 */
    st.delta_q20 = 104858U;
    st.k_us = 400ULL;
    st.has_k = true;
    st.cwnd_q10 = 80ULL << 10;

    u64 before_cwnd = st.cwnd_q10;
    u32 before_delta = st.delta_q20;
    u32 before_drun = st.delta_run_q20;
    u64 before_tgt = st.dq_target_us;
    u64 before_k = st.k_us;

    for (int i = 0; i < 50; i++)
        copa_v4_on_loss(&st, 1000000ULL + (u64)i * 50000ULL, false);

    assert(st.cwnd_q10 == before_cwnd);
    assert(st.delta_q20 == before_delta);
    assert(st.delta_run_q20 == before_drun);
    assert(st.dq_target_us == before_tgt);
    assert(st.k_us == before_k);
    assert(!st.competitive);
    printf("PASS test_loss_insensitivity\n");
}

static void test_dispersion_dd1_and_ramp_zero(void)
{
    /* Constant D/D/1 rate -> k == 0 */
    {
        struct copa_v4_state st;
        struct copa_v4_cfg cfg = { false, 0, 500, COPA_V4_DELTA_INIT_Q20 };
        copa_v4_init(&st, cfg, NULL, 0ULL, 20U);
        for (int i = 0; i < 16; i++)
            copa_v4_push_rate_bin(&st, 5000000ULL, 40000ULL);
        u64 k = 999ULL;
        assert(copa_v4_compute_dispersion_k(&st, &k));
        assert(k == 0ULL);
    }

    /* Smooth linear bandwidth ramp (40 -> 80 Mbps over 16 bins) -> detrended k ~ 0 */
    {
        struct copa_v4_state st;
        struct copa_v4_cfg cfg = { false, 0, 500, COPA_V4_DELTA_INIT_Q20 };
        copa_v4_init(&st, cfg, NULL, 0ULL, 20U);
        for (int i = 0; i < 16; i++)
            copa_v4_push_rate_bin(&st, 5000000ULL + (u64)i * 300000ULL, 40000ULL);
        u64 k = 999ULL;
        assert(copa_v4_compute_dispersion_k(&st, &k));
        assert(k <= 20ULL);
    }
    printf("PASS test_dispersion_dd1_and_ramp_zero\n");
}

static void test_dispersion_ack_agg_cancellation(void)
{
    /* Periodic boundary displacement eta_m - eta_{m-1}:
     * e.g., alternating high/low bin rates around 4.5 MB/s (ACK aggregation / TDD framing).
     * L=1 sees large k1, L=4 cancels internal eta -> (4*k4 - k1)/3 ~ 0. */
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = { false, 0, 500, COPA_V4_DELTA_INIT_Q20 };
    copa_v4_init(&st, cfg, NULL, 0ULL, 20U);

    for (int i = 0; i < 16; i++) {
        u64 r = (i % 2 == 0) ? 6000000ULL : 3000000ULL;
        copa_v4_push_rate_bin(&st, r, 40000ULL);
    }
    u64 k = 999ULL;
    assert(copa_v4_compute_dispersion_k(&st, &k));
    assert(st.last_k1_us > 1500ULL);
    assert(k <= 150ULL);
    printf("PASS test_dispersion_ack_agg_cancellation (k1=%llu k4=%llu k=%llu)\n",
           (unsigned long long)st.last_k1_us,
           (unsigned long long)st.last_k4_us,
           (unsigned long long)k);
}

static void test_dispersion_fading_recovery(void)
{
    /* (a) Independent i.i.d. rate noise across 40 ms bins: CV^2 = 0.25 -> k = dt*CV^2/2 = 5000 us */
    {
        struct copa_v4_state st;
        struct copa_v4_cfg cfg = { false, 0, 500, COPA_V4_DELTA_INIT_Q20 };
        unsigned int seed = 424242U;
        copa_v4_init(&st, cfg, NULL, 0ULL, 20U);

        u64 k_sum = 0ULL;
        int trials = 0;
        for (int i = 0; i < 60; i++) {
            seed = seed * 1103515245U + 12345U;
            double u = (((seed >> 16) & 0x7fff) / 32768.0) * 2.0 - 1.0; /* [-1, 1], var = 1/3 */
            /* scale std = 0.5 * mean -> amplitude = 0.5 * sqrt(3) = 0.866 */
            double r = 5000000.0 * (1.0 + 0.866 * u);
            if (r < 500000.0) r = 500000.0;
            copa_v4_push_rate_bin(&st, (u64)r, 40000ULL);
            if (i >= 19) {
                u64 k = 0ULL;
                if (copa_v4_compute_dispersion_k(&st, &k)) {
                    k_sum += k;
                    trials++;
                }
            }
        }
        u64 k_avg = k_sum / (u64)trials;
        assert(k_avg >= 2500ULL && k_avg <= 10000ULL);
        printf("PASS test_dispersion_fading_recovery white (k_avg=%llu us)\n",
               (unsigned long long)k_avg);
    }

    /* (b) Correlated two-state Markov fading (10 <-> 50 Mbps, mean 30, tau_c ~ 40 ms) */
    {
        struct copa_v4_state st;
        struct copa_v4_cfg cfg = { false, 0, 500, COPA_V4_DELTA_INIT_Q20 };
        unsigned int seed = 98765U;
        int state_hi = 1;
        copa_v4_init(&st, cfg, NULL, 0ULL, 20U);

        u64 k_sum = 0ULL;
        int trials = 0;
        for (int i = 0; i < 80; i++) {
            double r_acc = 0.0;
            for (int sub = 0; sub < 2; sub++) { /* two 20 ms sub-slots per 40 ms bin */
                seed = seed * 1103515245U + 12345U;
                double u = ((seed >> 16) & 0x7fff) / 32768.0;
                if (u < 0.25)
                    state_hi = !state_hi;
                r_acc += state_hi ? 6250000.0 : 1250000.0;
            }
            copa_v4_push_rate_bin(&st, (u64)(r_acc / 2.0), 40000ULL);
            if (i >= 19) {
                u64 k = 0ULL;
                if (copa_v4_compute_dispersion_k(&st, &k)) {
                    k_sum += k;
                    trials++;
                }
            }
        }
        u64 k_avg = k_sum / (u64)trials;
        printf("INFO markov k_avg=%llu us\n", (unsigned long long)k_avg);
        /* Discrete Markov 20ms slots with p=0.25: tau_c = 20/ln(2) = 28.85 ms,
         * asymptotic CV^2 = (2.5/3.75)^2 = 0.444 -> k ~ 12.8 ms (after 20-bin detrend ~ 8-12 ms) */
        assert(k_avg >= 4000ULL && k_avg <= 35000ULL);
        printf("PASS test_dispersion_fading_recovery markov (k_avg=%llu us)\n",
               (unsigned long long)k_avg);
    }
}

static void test_probe_empty_two_stage(void)
{
    /* (a) Empty queue at baseline: Stage 1 (0.90x) confirms empty and NEVER enters Stage 2 */
    {
        struct copa_v4_state st;
        struct copa_v4_cfg cfg = { false, -1, 500, COPA_V4_DELTA_INIT_Q20 };
        copa_v4_init(&st, cfg, NULL, 100000ULL, 40U);
        st.slow_start = false;
        st.first_empty_done = true;
        st.has_jitter = true;
        st.jitter_us = 2000ULL;
        st.base_rtt_us = 40000ULL;
        st.standing_us = 42000ULL;
        st.srtt_us = 42000ULL;
        st.bw_ewma_bps = 5000000ULL;
        st.recent_deliv_bps = 5000000ULL;

        copa_v4_start_probe_empty(&st, 200000ULL, 1448U, true, false);
        assert(st.phase == COPA_V4_PHASE_PROBE_EMPTY);
        assert(st.empty_stage == 1U);

        u64 t = 200000ULL;
        for (int i = 0; i < 40; i++) {
            t += 10000ULL;
            copa_v4_on_ack(&st, t, 42000ULL, 42000ULL, 2U, 1448U, 4500000ULL, false, false);
            assert(st.empty_stage <= 1U); /* stays 1 until Cruise (0) */
            if (st.phase == COPA_V4_PHASE_CRUISE)
                break;
        }
        assert(st.phase == COPA_V4_PHASE_CRUISE);
        assert(st.base_rtt_us == 40000ULL);
    }

    /* (b) Queued link: Stage 1 sees min_rtt drop at RTT 1 -> escalates to Stage 2 (0.75x) */
    {
        struct copa_v4_state st;
        struct copa_v4_cfg cfg = { false, -1, 500, COPA_V4_DELTA_INIT_Q20 };
        copa_v4_init(&st, cfg, NULL, 100000ULL, 60U);
        st.slow_start = false;
        st.first_empty_done = true;
        st.has_jitter = true;
        st.jitter_us = 0ULL;
        st.base_rtt_us = 40000ULL;
        st.standing_us = 60000ULL;
        st.srtt_us = 40000ULL;
        st.bw_ewma_bps = 5000000ULL;
        st.recent_deliv_bps = 5000000ULL;

        copa_v4_start_probe_empty(&st, 200000ULL, 1448U, true, false);
        assert(st.empty_stage == 1U);

        u64 t = 200000ULL;
        bool saw_stage2 = false;
        for (int i = 0; i < 50; i++) {
            t += 10000ULL;
            /* RTT 0 (~200-240 ms): 60 ms; RTT 1 (~240-280 ms): drops to 54 ms -> triggers Stage 2 */
            u64 rtt = (t < 245000ULL) ? 60000ULL : ((t < 290000ULL) ? 54000ULL : 40000ULL);
            copa_v4_on_ack(&st, t, rtt, 45000ULL, 2U, 1448U, 4000000ULL, false, false);
            if (st.phase == COPA_V4_PHASE_PROBE_EMPTY && st.empty_stage == 2U)
                saw_stage2 = true;
            if (st.phase == COPA_V4_PHASE_CRUISE)
                break;
        }
        assert(saw_stage2);
        assert(st.phase == COPA_V4_PHASE_CRUISE);
    }

    /* (c) Overestimated bw (+20%) with queue: min_rtt stays flat at 60ms, but standing > base+j -> MUST escalate Stage 2 & NOT lift R0 in Stage 1 */
    {
        struct copa_v4_state st;
        struct copa_v4_cfg cfg = { false, -1, 500, COPA_V4_DELTA_INIT_Q20 };
        copa_v4_init(&st, cfg, NULL, 100000ULL, 60U);
        st.slow_start = false;
        st.first_empty_done = true;
        st.has_jitter = true;
        st.jitter_us = 0ULL;
        st.base_rtt_us = 40000ULL;
        st.standing_us = 60000ULL;
        st.srtt_us = 40000ULL;
        st.bw_ewma_bps = 6000000ULL;
        st.recent_deliv_bps = 6000000ULL;
        copa_v4_mm_reset(&st.rtt_standing, 190000ULL, 60000ULL);

        copa_v4_start_probe_empty(&st, 200000ULL, 1448U, true, false);
        u64 t = 200000ULL;
        bool saw_stage2 = false;
        for (int i = 0; i < 60; i++) {
            t += 10000ULL;
            u64 rtt = (st.empty_stage == 2U) ? 40000ULL : 60000ULL;
            copa_v4_on_ack(&st, t, rtt, 45000ULL, 2U, 1448U, 5000000ULL, false, false);
            if (st.phase == COPA_V4_PHASE_PROBE_EMPTY && st.empty_stage == 2U)
                saw_stage2 = true;
            if (st.phase == COPA_V4_PHASE_CRUISE)
                break;
        }
        assert(saw_stage2);
        assert(st.base_rtt_us == 40000ULL);
    }
    printf("PASS test_probe_empty_two_stage\n");
}

static void test_dd1_wired_stays_at_delta_half(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = {
        .mode_switching = true,
        .jitter_us = -1,
        .theta_milli = 500,
        .init_delta_q20 = COPA_V4_DELTA_INIT_Q20,
    };
    copa_v4_init(&st, cfg, NULL, 100000ULL, 10U);

    u64 t_us = 100000ULL;
    u64 link_bps = 6250000ULL; /* 50 Mbps */
    u32 mss = 1448U;
    u64 pipe[20];
    for (int k = 0; k < 20; k++)
        pipe[k] = 360000ULL;

    for (int step = 0; step < 6000; step++) {
        t_us += 2000ULL;
        u64 pace = copa_v4_pacing_rate_bps(&st, mss);
        u64 cwnd_pkts = st.cwnd_q10 >> 10;
        u64 cwnd_rate = (cwnd_pkts * mss * 1000000ULL) / 40000ULL;
        u64 send_now = (pace > 0ULL && pace < cwnd_rate) ? pace : cwnd_rate;
        u64 arr_rate = pipe[step % 20];
        pipe[step % 20] = send_now;
        u64 deliv = arr_rate < link_bps ? arr_rate : link_bps;
        u64 q_us = (arr_rate > link_bps) ? ((arr_rate - link_bps) * 20000ULL) / link_bps : 150ULL;
        if (q_us > 15000ULL)
            q_us = 15000ULL;
        copa_v4_on_ack(&st, t_us, 40000ULL + q_us, 40000ULL + q_us,
                       2U, mss, deliv, false, false);
    }

    assert(st.has_jitter);
    assert(st.jitter_us <= 1000ULL);
    assert(st.k_us <= 50ULL);
    assert(st.delta_q20 >= 471859U); /* >= 0.45 */
    printf("PASS test_dd1_wired_stays_at_delta_half (j=%llu k=%llu delta=%.3f)\n",
           (unsigned long long)st.jitter_us,
           (unsigned long long)st.k_us,
           st.delta_q20 / 1048576.0);
}

static void test_starlink_jitter_unstarvation(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = {
        .mode_switching = false,
        .jitter_us = -1,
        .theta_milli = 500,
        .init_delta_q20 = COPA_V4_DELTA_INIT_Q20,
    };
    copa_v4_init(&st, cfg, NULL, 100000ULL, 10U);

    u64 t_us = 100000ULL;
    u64 link_bps = 4250000ULL; /* 34 Mbps */
    u32 mss = 1448U;
    double q_bytes = 0.0;
    double pipe[10];
    for (int k = 0; k < 10; k++)
        pipe[k] = 500000.0;

    for (int step = 0; step < 5000; step++) {
        t_us += 2000ULL; /* 10 seconds */
        u64 pace = copa_v4_pacing_rate_bps(&st, mss);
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
        copa_v4_on_ack(&st, t_us, 20000ULL + jit + q_us, 27000ULL,
                       2U, mss, (u64)deliv, false, false);
    }

    printf("INFO starlink: has_j=%d j=%llu tgt=%llu k=%llu delta=%.4f cwnd=%llu\n",
           st.has_jitter,
           (unsigned long long)st.jitter_us,
           (unsigned long long)st.dq_target_us,
           (unsigned long long)st.k_us,
           st.delta_q20 / 1048576.0,
           (unsigned long long)(st.cwnd_q10 >> 10));
    assert(st.has_jitter);
    assert(st.jitter_us >= 2500ULL && st.jitter_us <= 10000ULL);
    assert(st.dq_target_us > st.jitter_us + 1000ULL);
    /* 1 / (delta * j) must support >= 34 Mbps -> delta < 0.08 */
    assert(st.delta_q20 <= 85000U);
    printf("PASS test_starlink_jitter_unstarvation (j=%llu tgt=%llu delta=%.4f)\n",
           (unsigned long long)st.jitter_us,
           (unsigned long long)st.dq_target_us,
           st.delta_q20 / 1048576.0);
}

static void test_wireless_fading_and_jitter(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = {
        .mode_switching = false,
        .jitter_us = -1,
        .theta_milli = 500,
        .init_delta_q20 = COPA_V4_DELTA_INIT_Q20,
    };
    copa_v4_init(&st, cfg, NULL, 100000ULL, 10U);

    u64 t_us = 100000ULL;
    u32 mss = 1448U;
    double q_bytes = 0.0;
    double deliv_acc = 0.0;
    double pipe[23];
    for (int k = 0; k < 23; k++)
        pipe[k] = 320000.0;

    for (int step = 0; step < 8000; step++) {
        t_us += 2000ULL;
        double phase = (double)t_us / 100000.0;
        double cap_bps = 5000000.0 * (1.0 + 0.5 * sin(phase * 1.7) + 0.25 * cos(phase * 3.1));
        if (cap_bps < 1000000.0)
            cap_bps = 1000000.0;

        u64 pace = copa_v4_pacing_rate_bps(&st, mss);
        u64 cwnd_pkts = st.cwnd_q10 >> 10;
        u64 cwnd_rate = (cwnd_pkts * mss * 1000000ULL) / 46000ULL;
        double send_now = (double)((pace > 0ULL && pace < cwnd_rate) ? pace : cwnd_rate);
        if (send_now > 15000000.0)
            send_now = 15000000.0;
        double arr = pipe[step % 23];
        pipe[step % 23] = send_now;

        q_bytes += (arr - cap_bps) * 0.002;
        if (q_bytes < 0.0)
            q_bytes = 0.0;
        if (q_bytes > 500000.0)
            q_bytes = 500000.0;

        double deliv = (q_bytes > 0.0) ? cap_bps : (arr < cap_bps ? arr : cap_bps);
        deliv_acc += deliv * 0.002;
        u32 acked_pkts = (u32)(deliv_acc / (double)mss);
        if (acked_pkts == 0U)
            continue;
        deliv_acc -= (double)acked_pkts * (double)mss;

        u64 q_us = (u64)(q_bytes * 1e6 / 5000000.0);
        u64 jit = (step % 40 == 0) ? 0ULL : 6000ULL;
        u64 rtt = 40000ULL + jit + q_us;
        copa_v4_on_ack(&st, t_us, rtt, rtt, acked_pkts, mss, (u64)deliv, false, false);
    }

    printf("INFO wireless: j=%llu k1=%llu k4=%llu k=%llu dq*=%llu delta=%.4f\n",
           (unsigned long long)st.jitter_us,
           (unsigned long long)st.last_k1_us,
           (unsigned long long)st.last_k4_us,
           (unsigned long long)st.k_us,
           (unsigned long long)st.dq_target_us,
           st.delta_q20 / 1048576.0);
    assert(st.has_jitter);
    assert(st.jitter_us >= 3000ULL && st.jitter_us <= 10000ULL);
    assert(st.k_us > 50ULL);
    assert(st.dq_target_us > st.jitter_us + 1000ULL);
    assert(st.delta_q20 < 200000U);
    printf("PASS test_wireless_fading_and_jitter (j=%llu k=%llu dq*=%llu delta=%.4f)\n",
           (unsigned long long)st.jitter_us,
           (unsigned long long)st.k_us,
           (unsigned long long)st.dq_target_us,
           st.delta_q20 / 1048576.0);
}

static void test_base_rtt_handover_jump(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = {
        .mode_switching = true,
        .jitter_us = -1,
        .theta_milli = 500,
        .init_delta_q20 = COPA_V4_DELTA_INIT_Q20,
    };
    copa_v4_init(&st, cfg, NULL, 100000ULL, 20U);

    u64 t_us = 100000ULL;
    u32 mss = 1448U;
    for (int step = 0; step < 500; step++) {
        t_us += 4000ULL;
        copa_v4_on_ack(&st, t_us, 30000ULL, 30000ULL, 2U, mss, 5000000ULL, false, false);
    }
    assert(st.base_rtt_us == 30000ULL);

    for (int step = 0; step < 3000; step++) {
        t_us += 4000ULL;
        copa_v4_on_ack(&st, t_us, 80000ULL, 80000ULL, 2U, mss, 5000000ULL, false, false);
    }
    assert(st.base_rtt_us >= 75000ULL && st.base_rtt_us <= 85000ULL);
    printf("PASS test_base_rtt_handover_jump (new base_rtt=%llu us)\n",
           (unsigned long long)st.base_rtt_us);
}

static void test_probe_empty_delack_subtraction(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = { true, -1, 500, COPA_V4_DELTA_INIT_Q20 };
    copa_v4_init(&st, cfg, NULL, 100000ULL, 20U);
    st.slow_start = false;
    st.base_rtt_us = 100000ULL;
    st.standing_us = 100000ULL;
    st.srtt_us = 100000ULL;
    st.bw_ewma_bps = 200000ULL;
    st.recent_deliv_bps = 200000ULL;
    st.last_mss = 1448U;

    copa_v4_start_probe_empty(&st, 200000ULL, 1448U, false, false);
    assert(st.phase == COPA_V4_PHASE_PROBE_EMPTY);

    u64 t_us = 200000ULL;
    for (int i = 0; i < 40; i++) {
        t_us += 20000ULL;
        copa_v4_on_ack(&st, t_us, 110000ULL, 105000ULL, 2U, 1448U, 140000ULL, false, false);
        if (st.phase == COPA_V4_PHASE_CRUISE)
            break;
    }
    assert(st.phase == COPA_V4_PHASE_CRUISE);
    assert(st.has_jitter);
    assert(st.jitter_us <= 500ULL);
    printf("PASS test_probe_empty_delack_subtraction (j=%llu us)\n",
           (unsigned long long)st.jitter_us);
}

static void test_slow_start_single_spike_debounce(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = { true, -1, 500, COPA_V4_DELTA_INIT_Q20 };
    copa_v4_init(&st, cfg, NULL, 100000ULL, 10U);
    copa_v4_on_ack(&st, 100000ULL, 102000ULL, 102000ULL, 1U, 1448U, 1000000ULL, false, false);
    assert(st.slow_start);

    copa_v4_on_ack(&st, 160000ULL, 204000ULL, 102000ULL, 1U, 1448U, 1000000ULL, false, false);
    assert(st.slow_start);

    copa_v4_on_ack(&st, 165000ULL, 102000ULL, 102000ULL, 1U, 1448U, 1000000ULL, false, false);
    assert(st.slow_start);

    copa_v4_on_ack(&st, 230000ULL, 204000ULL, 102000ULL, 1U, 1448U, 1000000ULL, false, false);
    assert(st.slow_start);
    copa_v4_on_ack(&st, 256000ULL, 204000ULL, 102000ULL, 1U, 1448U, 1000000ULL, false, false);
    assert(!st.slow_start);
    printf("PASS test_slow_start_single_spike_debounce\n");
}

static void test_j_jump_recovery(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = { true, -1, 500, COPA_V4_DELTA_INIT_Q20 };
    copa_v4_init(&st, cfg, NULL, 100000ULL, 80U);
    st.slow_start = false;
    st.first_empty_done = true;
    st.has_jitter = true;
    st.jitter_us = 2000ULL;
    st.base_rtt_us = 20000ULL;
    st.peak_bdp_q10 = 100ULL << 10;
    st.bw_ewma_bps = 6000000ULL;
    st.recent_deliv_bps = 4000000ULL;
    copa_v4_mm_reset(&st.recent_cwnd_max, 100000ULL, 80ULL << 10);

    st.cwnd_q10 = 14ULL << 10;
    u64 t_us = 200000ULL;
    bool triggered_empty = false;
    for (int i = 0; i < 600; i++) {
        t_us += 4000ULL;
        u64 rtt = (i % 12 == 0) ? 20000ULL : 32000ULL;
        copa_v4_on_ack(&st, t_us, rtt, 30000ULL, 2U, 1448U, 4000000ULL, false, false);
        if (st.phase == COPA_V4_PHASE_PROBE_EMPTY)
            triggered_empty = true;
    }
    printf("INFO j_jump: triggered=%d j=%llu tgt=%llu delta=%.4f\n",
           triggered_empty,
           (unsigned long long)st.jitter_us,
           (unsigned long long)st.dq_target_us,
           st.delta_q20 / 1048576.0);
    assert(triggered_empty);
    assert(st.jitter_us >= 5000ULL);
    assert(st.delta_q20 <= 157286U);
    printf("PASS test_j_jump_recovery (j=%llu delta=%.4f)\n",
           (unsigned long long)st.jitter_us, st.delta_q20 / 1048576.0);
}

static void test_probe_empty_high_jitter_zero_old_j(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = { true, -1, 500, COPA_V4_DELTA_INIT_Q20 };
    copa_v4_init(&st, cfg, NULL, 100000ULL, 10U);
    st.slow_start = false;
    st.base_rtt_us = 20000ULL;
    st.bw_ewma_bps = 3000000ULL;
    st.recent_deliv_bps = 3000000ULL;

    copa_v4_start_probe_empty(&st, 200000ULL, 1448U, false, false);
    assert(st.phase == COPA_V4_PHASE_PROBE_EMPTY);
    assert(st.empty_stage == 2U);
    assert(st.jitter_us == 0ULL);

    /*
     * Simulate high oscillating jitter [20ms, 38ms] with infrequent R0 hits
     * so standing_us stays above base + 0 + tol and empty_round_min bounces.
     */
    u64 t_us = 200000ULL;
    for (int i = 0; i < 120 && st.phase == COPA_V4_PHASE_PROBE_EMPTY; i++) {
        t_us += 6000ULL;
        u64 rtt = (i == 3 || i == 15) ? 20500ULL
                  : ((i % 2 == 0) ? 26000ULL : 38000ULL);
        copa_v4_on_ack(&st, t_us, rtt, 30000ULL, 2U, 1448U, 2250000ULL, false, false);
    }
    assert(st.phase == COPA_V4_PHASE_CRUISE);
    assert(st.has_jitter);
    assert(st.first_empty_done);
    assert(st.jitter_us >= 3000ULL);
    assert(st.base_rtt_us == 20000ULL);
    printf("PASS test_probe_empty_high_jitter_zero_old_j (j=%llu base=%llu)\n",
           (unsigned long long)st.jitter_us, (unsigned long long)st.base_rtt_us);
}

static void test_probe_empty_cap_drop_no_false_r0_lift(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = { true, -1, 500, COPA_V4_DELTA_INIT_Q20 };
    copa_v4_init(&st, cfg, NULL, 490000ULL, 40U);
    st.slow_start = false;
    st.first_empty_done = true;
    st.has_jitter = true;
    st.jitter_us = 2000ULL;
    st.base_rtt_us = 20000ULL;
    st.srtt_us = 22000ULL;
    st.bw_ewma_bps = 5000000ULL;       /* 40 Mbps */
    st.recent_deliv_bps = 5000000ULL;

    copa_v4_start_probe_empty(&st, 500000ULL, 1448U, false, true);
    u64 initial_pacing = st.phase_pacing_bps;

    /* Simultaneous 3x capacity drop (12 Mbps = 1.5 MB/s) + growing queue 42ms -> 85ms */
    u64 t_us = 500000ULL;
    for (int i = 0; i < 180 && st.phase == COPA_V4_PHASE_PROBE_EMPTY; i++) {
        t_us += 6000ULL;
        u64 rtt = 42000ULL + (u64)i * 400ULL;
        copa_v4_on_ack(&st, t_us, rtt, 50000ULL, 2U, 1448U, 1500000ULL, false, false);
    }
    assert(st.phase == COPA_V4_PHASE_CRUISE);
    assert(st.empty_ref_bw_bps < initial_pacing);
    assert(st.base_rtt_us == 20000ULL);
    printf("PASS test_probe_empty_cap_drop_no_false_r0_lift (base=%llu ref_bw=%llu)\n",
           (unsigned long long)st.base_rtt_us, (unsigned long long)st.empty_ref_bw_bps);
}

static void test_rate_bin_ignores_empty_queue_cwnd_dip(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = { true, -1, 500, COPA_V4_DELTA_INIT_Q20 };
    copa_v4_init(&st, cfg, NULL, 100000ULL, 125U);
    st.slow_start = false;
    st.first_empty_done = true;
    st.has_jitter = true;
    st.jitter_us = 0ULL;
    st.base_rtt_us = 42000ULL;
    st.bw_ewma_bps = 4375000ULL; /* 35 Mbps */
    st.recent_deliv_bps = 4375000ULL;

    u64 t_us = 100000ULL;
    for (int i = 0; i < 400; i++) {
        t_us += 5000ULL;
        bool dip = ((i / 10) % 4) == 2;
        u32 acked = dip ? 10U : 15U;
        u64 rtt = 42000ULL; /* empty queue dq_us == 0 */
        u64 deliv = dip ? 2800000ULL : 4375000ULL;
        copa_v4_on_ack(&st, t_us, rtt, 42000ULL, acked, 1448U, deliv, false, false);
    }
    assert(st.k_us == 0ULL);
    assert(st.delta_q20 == COPA_V4_DELTA_MAX_Q20);
    printf("PASS test_rate_bin_ignores_empty_queue_cwnd_dip (k=%llu delta=%.4f)\n",
           (unsigned long long)st.k_us, st.delta_q20 / 1048576.0);
}

static void test_handover_r0_lift_under_cwnd_starvation(void)
{
    struct copa_v4_state st;
    struct copa_v4_cfg cfg = { true, -1, 500, COPA_V4_DELTA_INIT_Q20 };
    copa_v4_init(&st, cfg, NULL, 100000ULL, 5U);
    st.slow_start = false;
    st.first_empty_done = true;
    st.has_jitter = true;
    st.jitter_us = 0ULL;
    st.base_rtt_us = 42000ULL;
    st.peak_bdp_q10 = 100ULL << 10;
    st.bw_ewma_bps = 110000ULL; /* starved ~0.9 Mbps -> raw 3*pkt_us ~ 39ms */
    st.recent_deliv_bps = 110000ULL;

    u64 t_us = 100000ULL;
    for (int i = 0; i < 400; i++) {
        t_us += 10000ULL;
        copa_v4_on_ack(&st, t_us, 55000ULL, 55000ULL, 2U, 1448U, 1500000ULL, false, false);
    }
    assert(st.base_rtt_us >= 53000ULL && st.base_rtt_us <= 56000ULL);
    printf("PASS test_handover_r0_lift_under_cwnd_starvation (new base=%llu)\n",
           (unsigned long long)st.base_rtt_us);
}

int main(void)
{
    test_loss_insensitivity();
    test_dispersion_dd1_and_ramp_zero();
    test_dispersion_ack_agg_cancellation();
    test_dispersion_fading_recovery();
    test_probe_empty_two_stage();
    test_dd1_wired_stays_at_delta_half();
    test_starlink_jitter_unstarvation();
    test_wireless_fading_and_jitter();
    test_base_rtt_handover_jump();
    test_probe_empty_delack_subtraction();
    test_slow_start_single_spike_debounce();
    test_j_jump_recovery();
    test_probe_empty_high_jitter_zero_old_j();
    test_probe_empty_cap_drop_no_false_r0_lift();
    test_rate_bin_ignores_empty_queue_cwnd_dip();
    test_handover_r0_lift_under_cwnd_starvation();
    printf("ALL v4 tests PASSED!\n");
    return 0;
}
