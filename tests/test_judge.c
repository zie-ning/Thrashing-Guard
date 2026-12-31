/*
 * test_judge.c - 스래싱 판단 함수 단위 테스트
 *
 * 실제 시계나 /proc 없이 숫자만으로 상황을 재현한다. 한 샘플은 250 ms이고,
 * "pct%"는 그 250 ms 중 pct%를 시스템 full stall로 보냈다는 뜻이다.
 * io 경로 시험은 Z=50%, Y_io=5%를 쓴다.
 * 기본 설정: N=10초(40칸), X=40%, Y=10%, 자격 10%, 증가 인정 1%, 유예 30초, 쿨다운 60초.
 * 전체 메모리는 1 GiB로 가정한다(자격 약 102 MiB, 증가 인정 약 10 MiB).
 * 첫 샘플은 시스템 full의 기준점만 잡으므로 시스템 윈도는 41번째 샘플에서 처음 찬다.
 * 후보 사용량 윈도는 매 샘플 쌓으므로 40번째 샘플에서 찬다.
 */
#include <string.h>

#include "judge.h"
#include "tg_test.h"

#define SEC(x) ((uint64_t)(x) * 1000000000ull)
#define MIB(x) ((uint64_t)(x) << 20)
#define NC 3
#define TICK_NS 250000000ull
#define PCT_US 2500ull /* 250 ms의 1% = 2500 us */

static const char *const NAMES[NC] = {"A", "B", "C"};

struct sim {
    struct tg_config cfg;
    struct tg_policy pol;
    struct tg_judge j;
    uint64_t now;
    uint64_t sys_us;
    uint64_t total;
    uint64_t avail;
    uint64_t mem[NC];
    uint64_t first_seen[NC];
    bool prot[NC];
    bool killed[NC];
    uint32_t nc;
    bool io_on;          /* io 압력 샘플을 넘긴다 */
    uint64_t io_us;      /* io full 누적 */
    uint32_t io_tick_pct; /* 한 샘플(250 ms) 중 io full 비율 */
    uint32_t absent; /* 비트가 켜진 후보는 이번 샘플에서 빠진다 */
    uint32_t unread; /* 비트가 켜진 후보는 이번 샘플에서 사용량을 읽지 못했다 */
    struct tg_cand_sample cs[NC];
    int ticks;
};

static void sim_init(struct sim *s, uint32_t nc)
{
    memset(s, 0, sizeof(*s));
    tg_config_defaults(&s->cfg);
    s->cfg.full_pct = 40; /* 시험의 숫자는 X=40%를 전제로 한다. 기본값(10%)과는 별개다 */
    tg_policy_init(&s->pol, s->cfg.cooldown_sec, s->cfg.max_kills_per_hour);
    tg_judge_init(&s->j, &s->cfg);
    s->now = SEC(1000);
    s->total = MIB(1024);
    s->avail = MIB(50); /* 4.9%: 보호선(10%) 이하 */
    s->nc = nc;
    for (uint32_t i = 0; i < nc; i++)
        s->mem[i] = MIB(400);
}

static struct tg_decision sim_tick(struct sim *s, uint32_t sys_pct)
{
    struct tg_sample smp = {0};
    uint32_t n = 0;

    s->ticks++;
    s->now += TICK_NS;
    s->sys_us += sys_pct * PCT_US;
    for (uint32_t i = 0; i < s->nc; i++) {
        if ((s->absent >> i) & 1u)
            continue;
        s->cs[n].pid = 100 + i;
        s->cs[n].name = NAMES[i];
        s->cs[n].killed = s->killed[i];
        s->cs[n].mem_bytes = s->mem[i];
        s->cs[n].first_seen_ns = s->first_seen[i];
        s->cs[n].is_protected = s->prot[i];
        s->cs[n].unread = ((s->unread >> i) & 1u) != 0;
        n++;
    }
    smp.now_ns = s->now;
    smp.sys_full_total_us = s->sys_us;
    s->io_us += s->io_tick_pct * PCT_US;
    smp.io_valid = s->io_on;
    smp.io_full_total_us = s->io_us;
    smp.mem_available_bytes = s->avail;
    smp.mem_total_bytes = s->total;
    smp.cand = s->cs;
    smp.ncand = n;
    return tg_judge_tick(&s->j, &smp, &s->pol);
}

/* 같은 입력으로 최대 max번 돌리며 WATCHING이 아닌 첫 결정을 돌려준다. */
static struct tg_decision run_until(struct sim *s, int max, uint32_t sys_pct)
{
    struct tg_decision d;

    memset(&d, 0, sizeof(d));
    for (int i = 0; i < max; i++) {
        d = sim_tick(s, sys_pct);
        if (d.kind != TG_J_WATCHING)
            return d;
    }
    return d;
}

static void test_idle_without_trigger(void)
{
    struct sim s;
    struct tg_decision d;

    sim_init(&s, 1);
    d = sim_tick(&s, 50);
    TG_CHECK(d.kind == TG_J_IDLE);
    TG_CHECK_EQ_U64(s.ticks, 1);

    /* 트리거를 두 번 불러도 관찰은 한 번만 시작한다 */
    tg_judge_trigger(&s.j);
    tg_judge_trigger(&s.j);
    d = sim_tick(&s, 50);
    TG_CHECK(d.kind == TG_J_WATCHING);
}

static void test_sustained_thrash_kills(void)
{
    struct sim s;
    struct tg_decision d;
    const struct tg_cand_stat *st;
    uint32_t n;

    sim_init(&s, 3);
    s.mem[1] = MIB(50); /* 자격 미달 */
    s.mem[2] = MIB(300);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 50);

    /* 최소 감지 지연: 첫 샘플은 기준점, 40칸이 차는 41번째에 결정 */
    TG_CHECK_EQ_U64(s.ticks, 41);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 0); /* 증가 중인 후보가 없으니 가장 큰 A(400 MiB) */
    TG_CHECK_EQ_U64(d.sys_avg_x100, 5000);
    TG_CHECK_EQ_U64(d.cand_max_bytes, MIB(400));
    TG_CHECK_EQ_U64(d.cand_growth_bytes, 0);
    TG_CHECK(!d.cand_growing);

    /* 후보별 지표가 로그용으로 남는다 */
    st = tg_judge_stats(&s.j, &n);
    TG_CHECK_EQ_U64(n, 3);
    TG_CHECK(st[0].eligible);
    TG_CHECK(!st[1].eligible);
    TG_CHECK_EQ_U64(st[1].max_bytes, MIB(50));
    TG_CHECK(st[2].eligible);

    /* 종료 결정 뒤에는 대기로 돌아간다 */
    d = sim_tick(&s, 50);
    TG_CHECK(d.kind == TG_J_IDLE);
}

static void test_short_burst_calm(void)
{
    struct sim s;
    struct tg_decision d;
    bool killed = false;
    bool calm = false;

    /* 1초(4샘플) 80% 버스트 후 10%: 평균 17%라 X/2(20%) 미만이라 관찰을 끝낸다 */
    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    for (int t = 1; t <= 60 && !calm && !killed; t++) {
        d = sim_tick(&s, (t >= 2 && t <= 5) ? 80 : 10);
        killed = d.kind == TG_J_KILL;
        if (d.kind == TG_J_IDLE && d.reason == TG_R_CALM) {
            calm = true;
            TG_CHECK_EQ_U64(s.ticks, 41);
        }
    }
    TG_CHECK(!killed);
    TG_CHECK(calm);
}

static void test_known_weakness_long_burst(void)
{
    struct sim s;
    struct tg_decision d;
    struct tg_decision last;

    /*
     * 특성 확인(characterization): 5초(20샘플) 80% 버스트 후 5%는 10초 평균이 42.5%라 X를 넘어
     * 종료 결정이 난다. 평균형의 알려진 약점이며, 비율형 등으로 바꾸면 이 테스트가 바뀌어야 한다.
     */
    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    memset(&last, 0, sizeof(last));
    for (int t = 1; t <= 41; t++) {
        d = sim_tick(&s, (t >= 2 && t <= 21) ? 80 : 5);
        last = d;
    }
    TG_CHECK(last.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(last.sys_avg_x100, 4250);
}

static void test_fluctuating_thrash_detected(void)
{
    struct sim s;
    struct tg_decision d;

    /* 70%와 20%가 번갈아 나오는 출렁이는 스래싱: 평균 45%라 감지한다 (연속형이면 놓칠 상황) */
    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    memset(&d, 0, sizeof(d));
    for (int t = 1; t <= 41; t++)
        d = sim_tick(&s, (t % 2 == 1) ? 70 : 20);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(d.sys_avg_x100, 4500);
}

static void test_gradual_rise(void)
{
    struct sim s;
    struct tg_decision d;

    /* 30%는 X/2 이상 X 미만이라 윈도가 차도 계속 관찰만 한다 */
    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 41, 30);
    TG_CHECK(d.kind == TG_J_WATCHING);
    TG_CHECK_EQ_U64(d.sys_avg_x100, 3000);

    /* 60%로 오르면 윈도 평균이 40%를 넘는 14번째 샘플에 결정한다 (30 + 0.75k >= 40) */
    d = run_until(&s, 30, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(s.ticks, 55);
}

static void test_mem_available_guard(void)
{
    struct sim s;
    struct tg_decision d;

    sim_init(&s, 1);
    s.avail = MIB(300); /* 29%: 여유가 충분하다 */
    tg_judge_trigger(&s.j);

    /* 압력은 높지만 여유 메모리가 있으면 종료하지 않는다. 같은 사유는 한 번만 알린다 */
    d = run_until(&s, 100, 60);
    TG_CHECK_EQ_U64(s.ticks, 41);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_MEM_AVAILABLE);
    TG_CHECK(d.avail_x100 > 2800 && d.avail_x100 < 3000);
    d = run_until(&s, 20, 60);
    TG_CHECK(d.kind == TG_J_WATCHING);

    /* 여유가 보호선 아래로 내려가면 바로 종료 결정 */
    s.avail = MIB(100); /* 9.8% */
    d = sim_tick(&s, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.avail_x100 <= 1000);
}

static void test_mem_total_zero(void)
{
    struct sim s;
    struct tg_decision d;

    /* 전체 메모리를 모르면(0) 종료하지 않는다 */
    sim_init(&s, 1);
    s.total = 0;
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_MEM_AVAILABLE);
}

static void test_growing_beats_big(void)
{
    struct sim s;
    struct tg_decision d;

    /* A: 윈도 이전에 600 MiB를 잡고 가만히 있음, B: 정상 앱처럼 서서히 증가(약 +39 MiB) */
    sim_init(&s, 2);
    tg_judge_trigger(&s.j);
    memset(&d, 0, sizeof(d));
    for (int t = 1; t <= 41; t++) {
        s.mem[0] = MIB(600);
        s.mem[1] = MIB(150) + MIB(1) * (uint64_t)t;
        d = sim_tick(&s, 60);
    }
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 1);
    TG_CHECK(d.cand_growing);
    TG_CHECK_EQ_U64(d.cand_growth_bytes, MIB(39));
}

static void test_larger_growth_wins(void)
{
    struct sim s;
    struct tg_decision d;

    /* 둘 다 늘어나면 증가량이 큰 쪽(크기가 아니라) */
    sim_init(&s, 2);
    tg_judge_trigger(&s.j);
    memset(&d, 0, sizeof(d));
    for (int t = 1; t <= 41; t++) {
        s.mem[0] = MIB(500) + MIB(1) * (uint64_t)t;
        s.mem[1] = MIB(100) + MIB(3) * (uint64_t)t;
        d = sim_tick(&s, 60);
    }
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 1);
    TG_CHECK_EQ_U64(d.cand_growth_bytes, MIB(117));
}

static void test_growth_threshold(void)
{
    struct sim s;
    struct tg_decision d;

    /* 증가량이 전체의 1%(약 10.2 MiB) 미만이면 증가 중으로 보지 않고 크기로 고른다 */
    sim_init(&s, 2);
    tg_judge_trigger(&s.j);
    memset(&d, 0, sizeof(d));
    for (int t = 1; t <= 41; t++) {
        s.mem[0] = MIB(600);
        s.mem[1] = MIB(150) + (uint64_t)t * 131072ull; /* 0.125 MiB씩, 윈도 증가 약 4.9 MiB */
        d = sim_tick(&s, 60);
    }
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 0);
    TG_CHECK(!d.cand_growing);
}

static void test_size_tiebreak_and_order(void)
{
    struct sim s;
    struct tg_decision d;

    /* 증가 중인 후보가 없으면 가장 큰 것 */
    sim_init(&s, 3);
    s.mem[0] = MIB(200);
    s.mem[1] = MIB(500);
    s.mem[2] = MIB(300);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 1);

    /* 크기도 같으면 앞 번호 */
    sim_init(&s, 3);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 0);
}

static void test_burst_uses_window_max(void)
{
    struct sim s;
    struct tg_decision d;

    /* A는 윈도 안에서 300 MiB를 잡았다 놓기를 반복한다. 마지막 샘플(41번째)은 해제 구간이지만 최대로 자격을 판단한다 */
    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    memset(&d, 0, sizeof(d));
    for (int t = 1; t <= 41; t++) {
        s.mem[0] = ((t + 4) % 8 < 4) ? MIB(300) : MIB(20);
        d = sim_tick(&s, 60);
    }
    TG_CHECK_EQ_U64(s.mem[0], MIB(20)); /* 마지막 샘플이 실제로 해제 구간인지 확인 */
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(d.cand_max_bytes, MIB(300));
}

static void test_huge_memory_not_saturated(void)
{
    struct sim s;
    struct tg_decision d;

    /* 8 TiB 호스트에서 5 TiB와 6 TiB 후보가 같은 값으로 뭉개지지 않는다 */
    sim_init(&s, 2);
    s.total = 8ull << 40;
    s.avail = 100ull << 30;
    s.mem[0] = 5ull << 40;
    s.mem[1] = 6ull << 40;
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 1);
    TG_CHECK_EQ_U64(d.cand_max_bytes, 6ull << 40);
}

static void test_long_gap_discards_window(void)
{
    struct sim s;
    struct tg_decision d;

    /* 압력이 높은 채 30틱을 쌓았지만 윈도(40칸)는 아직 덜 찼다 */
    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 30, 60);
    TG_CHECK(d.kind == TG_J_WATCHING);

    /*
     * 30초 동안 샘플을 못 읽은 뒤 복구된다(윈도 10초보다 긴 공백). 공백 앞쪽에 압력이 있었더라도
     * 그 자료로 곧바로 종료하면 안 된다. 윈도를 버리고 새 기준점부터 다시 쌓는다.
     */
    s.now += 120 * TICK_NS;
    s.sys_us += 120 * 150000ull;
    d = sim_tick(&s, 60);
    TG_CHECK(d.kind == TG_J_WATCHING);
    d = run_until(&s, 35, 60);
    TG_CHECK(d.kind == TG_J_WATCHING); /* 옛 자료를 쓰면 이 안에 종료 결정이 났을 상황 */
    d = run_until(&s, 20, 60);
    TG_CHECK(d.kind == TG_J_KILL);
}

static void test_no_culprit_then_found(void)
{
    struct sim s;
    struct tg_decision d;

    /* 시스템은 힘든데 모든 후보가 자격(전체의 10%)에 못 미친다 */
    sim_init(&s, 2);
    s.mem[0] = MIB(50);
    s.mem[1] = MIB(60);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 60);
    TG_CHECK_EQ_U64(s.ticks, 41);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_NO_CULPRIT);

    /* A가 커지면 윈도 최대가 바로 올라 다음 샘플에 종료 결정 */
    s.mem[0] = MIB(400);
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 0);
    TG_CHECK_EQ_U64(s.ticks, 42);
}

/* 보호 대상과 이미 종료 신호를 보낸 후보는 건너뛰고 다음 것을 고른다 */
static void test_unkillable_is_not_ranked(void)
{
    for (int k = 0; k < 2; k++) {
        struct sim s;
        struct tg_decision d;
        uint32_t n;

        sim_init(&s, 3);
        s.mem[0] = MIB(600);
        s.mem[1] = MIB(300);
        s.mem[2] = MIB(200);
        (k == 0 ? s.prot : s.killed)[0] = true;
        tg_judge_trigger(&s.j);
        d = run_until(&s, 100, 60);
        TG_CHECK(d.kind == TG_J_KILL);
        TG_CHECK(d.cand_index == 1);
        TG_CHECK_EQ_U64(d.cand_max_bytes, MIB(300));
        TG_CHECK(tg_judge_stats(&s.j, &n)[0].qualified && !tg_judge_stats(&s.j, &n)[0].eligible);

        /* B를 처리하지 못하면 C, 그다음은 없다 */
        TG_CHECK(tg_judge_next(&s.j, 1u << 1, &d) == 2);
        TG_CHECK(tg_judge_next(&s.j, (1u << 1) | (1u << 2), &d) == TG_NEXT_NONE);
        TG_CHECK(d.cand_index == 2); /* 찾지 못하면 d를 바꾸지 않는다 */
    }
}

/* 큰 것이 종료할 수 없는 것뿐이면 그 사실을 알리고 계속 지켜본다. 유예 중인 보호 대상을 기다리지도 않는다 */
static void test_only_unkillable(void)
{
    struct sim s;
    struct tg_decision d;

    sim_init(&s, 2);
    s.mem[1] = MIB(50);
    s.prot[0] = true;
    s.first_seen[0] = s.now;
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 60);
    TG_CHECK_EQ_U64(s.ticks, 41);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_NO_KILLABLE);
    s.mem[1] = MIB(300);
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 1);
}

/*
 * 큰 프로세스가 10초마다 죽고 새로 뜬다. 유예를 매번 처음부터 세면 영영 종료하지 못한다. 기다린 시간이
 * 합쳐 30초가 되면 유예 중이어도 종료한다.
 */
static void test_grace_wait_is_bounded(void)
{
    struct sim s;
    struct tg_decision d;
    int held = 0;

    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    for (int i = 0; i < 400; i++) {
        if (i % 40 == 0)
            s.first_seen[0] = s.now + TICK_NS;
        d = sim_tick(&s, 60);
        if (d.kind == TG_J_KILL)
            break;
        if (d.window_full)
            held++;
    }
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(held, 120);

    /* 종료한 뒤 같은 관찰을 이어 가면 이미 기다린 시간을 다시 기다리지 않는다 */
    s.first_seen[0] = s.now + TICK_NS;
    tg_judge_restart(&s.j);
    s.ticks = 0;
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(s.ticks, 41);

    /* 새 관찰이면 처음부터 센다 */
    s.first_seen[0] = s.now + TICK_NS;
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_GRACE);
}

static void test_grace_excludes_candidate(void)
{
    struct sim s;
    struct tg_decision d;

    sim_init(&s, 1);
    s.first_seen[0] = s.now; /* 방금 담긴 후보 */
    tg_judge_trigger(&s.j);

    d = run_until(&s, 100, 60);
    TG_CHECK_EQ_U64(s.ticks, 41);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_GRACE);

    /* 같은 사유는 다시 알리지 않고, 유예(30초 = 120샘플)가 끝나는 순간 종료 결정이 난다 */
    d = run_until(&s, 200, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(s.ticks, 120);
}

static void test_grace_top_holds_others(void)
{
    struct sim s;
    struct tg_decision d;

    /* 1등(더 큰 A)이 유예 중이면 B를 대신 종료하지 않는다 */
    sim_init(&s, 2);
    s.mem[0] = MIB(600);
    s.mem[1] = MIB(150);
    s.first_seen[0] = s.now;
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_GRACE);
    d = run_until(&s, 200, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 0);
    TG_CHECK_EQ_U64(s.ticks, 120);

    /* 유예 중인 것이 1등이 아니면 1등을 그대로 종료한다 */
    sim_init(&s, 2);
    s.mem[0] = MIB(600);
    s.mem[1] = MIB(150);
    s.first_seen[1] = s.now;
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 0);
    /* 그 1등을 처리할 수 없어 다음을 찾을 때 유예 중인 것은 고르지 않는다 */
    TG_CHECK(tg_judge_next(&s.j, 1u, &d) == TG_NEXT_HOLD);
}

static void test_late_entrant_holds_before_window_full(void)
{
    struct sim s;
    struct tg_decision d;

    /* 큰 B가 관찰 도중에 표에 들어온다. 윈도가 덜 찼어도 유예 중인 1등이므로 A를 대신 종료하지 않는다 */
    sim_init(&s, 2);
    s.mem[0] = MIB(150);
    s.mem[1] = MIB(600);
    s.absent = 2u;
    tg_judge_trigger(&s.j);
    d = run_until(&s, 36, 60);
    TG_CHECK(d.kind == TG_J_WATCHING);
    s.absent = 0;
    s.first_seen[1] = s.now + TICK_NS; /* 다음 샘플에서 처음 담긴다 */
    d = run_until(&s, 100, 60);
    TG_CHECK_EQ_U64(s.ticks, 41);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_GRACE);
    /* 유예가 끝나면 B를 종료한다 */
    d = run_until(&s, 200, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.cand_index == 1);
}

static void test_policy_blocks(void)
{
    struct sim s;
    struct tg_decision d;

    /* 쿨다운: 관찰 시작 시점에 방금 종료한 기록이 있다 */
    sim_init(&s, 1);
    tg_policy_record_kill(&s.pol, s.now);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 60);
    TG_CHECK_EQ_U64(s.ticks, 41);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_COOLDOWN);
    /* 같은 사유는 반복하지 않고, 쿨다운 60초(240샘플)가 끝나는 순간 종료 결정 */
    d = run_until(&s, 400, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(s.ticks, 240);

    /* 시간당 상한: 쿨다운은 지났지만 1시간 안에 이미 상한만큼 종료했다 */
    sim_init(&s, 1);
    tg_policy_init(&s.pol, 60, 1);
    tg_policy_record_kill(&s.pol, s.now - SEC(70));
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_HOURLY_LIMIT);
    d = run_until(&s, 400, 60);
    TG_CHECK(d.kind == TG_J_WATCHING); /* 100초가 더 지나도 종료하지 않는다 */
}

static void test_counter_reset(void)
{
    struct sim s;
    struct tg_decision d;

    /* 21번째 샘플에서 누적 카운터가 0으로 돌아간다. 증가분 0으로 본다. */
    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    memset(&d, 0, sizeof(d));
    for (int t = 1; t <= 41; t++) {
        if (t == 21)
            s.sys_us = 0;
        d = sim_tick(&s, 50);
    }
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(d.sys_avg_x100, 4875); /* 39칸 x 50% / 40칸 */
}

static void test_gap_equal_to_window_discards_old(void)
{
    struct sim s;
    struct tg_decision d;

    /* 압력 100%로 38칸을 쌓은 뒤 정확히 윈도 길이(10초) 동안 샘플이 없었다. 공백 동안 압력은 없었다 */
    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 39, 100);
    TG_CHECK(d.kind == TG_J_WATCHING);
    s.now += 39 * TICK_NS; /* sim_tick이 한 틱을 더해 공백은 40틱 = 10초 */
    d = sim_tick(&s, 0);

    /*
     * 옛 100% 자료가 남아 있으면 평균이 40%를 넘어 종료한다. 시간 기준으로 오래된 칸을 빼므로
     * 최근 10초(압력 없음)만 보고 진정으로 판단한다.
     */
    TG_CHECK(d.kind == TG_J_IDLE);
    TG_CHECK(d.reason == TG_R_CALM);
    TG_CHECK_EQ_U64(d.sys_avg_x100, 0);
}

static void test_short_gap_keeps_recent_data(void)
{
    struct sim s;
    struct tg_decision d;

    /* 윈도보다 짧은 공백(2초)에서는 최근 자료를 버리지 않는다. 압력이 계속되면 곧 종료 결정이 난다 */
    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 30, 60);
    TG_CHECK(d.kind == TG_J_WATCHING);
    s.now += 7 * TICK_NS;
    s.sys_us += 7 * 150000ull;
    d = run_until(&s, 20, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.sys_avg_x100 >= 5900 && d.sys_avg_x100 <= 6100);
}

static void test_straddling_gap_is_conservative(void)
{
    struct sim s;
    struct tg_decision d;

    /* 30%로 윈도를 채운다. 관찰은 이어지지만 종료하지 않는다 */
    sim_init(&s, 1);
    s.avail = MIB(300); /* 이후 한동안 여유 메모리가 충분해 종료하지 않는다 */
    tg_judge_trigger(&s.j);
    d = run_until(&s, 41, 30);
    TG_CHECK(d.kind == TG_J_WATCHING);

    /* 8초 공백: 앞 7초에만 압력이 100%였다. 이후 압력은 없다 */
    s.now += 31 * TICK_NS;
    s.sys_us += 7000000ull;
    d = sim_tick(&s, 0);
    TG_CHECK(d.kind != TG_J_KILL);
    d = run_until(&s, 23, 0);

    /*
     * 공백 뒤 6초가 지났다. 최근 10초 안에는 공백의 마지막 4초만 있다. 칸을 통째로 쓰면
     * 평균이 7/14 = 50%라 종료하지만, 압력이 윈도 밖에서 먼저 있었다고 가정하면 3/10 = 30%다.
     */
    s.avail = MIB(50);
    d = sim_tick(&s, 0);
    TG_CHECK(d.kind != TG_J_KILL);
    TG_CHECK_EQ_U64(d.sys_avg_x100, 3000);
}

static void test_stale_candidate_peak_is_ignored(void)
{
    struct sim s;
    struct tg_decision d;

    /* A는 600 MiB로 30틱을 보낸 뒤 20 MiB로 내려간다. 여유 메모리는 충분해 종료하지 않는다 */
    sim_init(&s, 1);
    s.avail = MIB(300);
    s.mem[0] = MIB(600);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 30, 60);
    TG_CHECK(d.kind == TG_J_SKIP || d.kind == TG_J_WATCHING);
    s.mem[0] = MIB(20);

    /* 8초 공백 뒤 샘플이 이어진다. 600 MiB 샘플은 아직 10초 안이다 */
    s.now += 31 * TICK_NS;
    s.sys_us += 32 * 150000ull;
    d = sim_tick(&s, 60);
    TG_CHECK(d.kind != TG_J_KILL);
    d = run_until(&s, 8, 60); /* 600 MiB 샘플이 10초보다 오래됐다 */

    /* 오래된 최대값(600 MiB)으로 자격을 판단해 종료하면 안 된다 */
    s.avail = MIB(50);
    d = sim_tick(&s, 60);
    TG_CHECK(d.kind != TG_J_KILL);
}

static void test_reused_pid_restarts_window(void)
{
    struct sim s;
    struct tg_decision d;

    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 30, 10); /* 압력이 낮아 계속 관찰만 한다 */
    TG_CHECK(d.kind == TG_J_WATCHING);

    /* PID가 재사용됐다(발견 시각이 달라짐). 옛 사용량 기록을 버린다 */
    s.first_seen[0] = s.now - SEC(500);
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_NO_CANDIDATE); /* 새 기록이 윈도를 채우기 전 */
    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(s.ticks, 70); /* 변경 다음 틱(31번째)부터 40칸이 모이는 70번째 */
}

static void test_candidate_disappears(void)
{
    struct sim s;
    struct tg_decision d;

    /* 30번째 샘플에서 후보가 한 번 사라졌다 돌아오면 그 후보의 윈도는 처음부터 다시 쌓는다 */
    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    d = run_until(&s, 29, 60);
    TG_CHECK(d.kind == TG_J_WATCHING);
    s.absent = 1;
    d = sim_tick(&s, 60);
    TG_CHECK(d.kind == TG_J_WATCHING);
    s.absent = 0;

    d = run_until(&s, 100, 60);
    TG_CHECK_EQ_U64(s.ticks, 41);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_NO_CANDIDATE);

    d = run_until(&s, 100, 60);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(s.ticks, 70); /* 복귀한 31번째 샘플부터 40칸이 모이는 70번째 */
}

/* 읽지 못한 후보는 최근 10초 안의 기록으로 판단하고, 그보다 오래 읽지 못하면 빠진다 */
static void test_unread_candidate_uses_history(void)
{
    static const int misses[] = {1, 20, 40, 41};

    for (size_t k = 0; k < sizeof(misses) / sizeof(misses[0]); k++) {
        struct sim s;
        struct tg_decision d;

        sim_init(&s, 2);
        s.mem[1] = MIB(300); /* A(400 MiB)가 원인이고 B는 무고하다 */
        s.avail = MIB(600);  /* 여유 메모리가 많아 아직 종료하지 않는다 */
        tg_judge_trigger(&s.j);
        for (int i = 0; i < 45; i++)
            d = sim_tick(&s, 60);

        s.unread = 1;
        s.mem[0] = 0; /* 읽지 못한 값은 쓰지 않아야 한다 */
        for (int i = 0; i < misses[k] - 1; i++)
            d = sim_tick(&s, 60);
        s.avail = MIB(50);
        d = sim_tick(&s, 60);
        TG_CHECK(d.kind == TG_J_KILL);
        TG_CHECK_EQ_U64((uint64_t)d.cand_index, misses[k] <= 40 ? 0 : 1);
        TG_CHECK_EQ_U64(d.cand_max_bytes, misses[k] <= 40 ? MIB(400) : MIB(300));
    }
}

static void test_irregular_interval(void)
{
    struct sim s;
    struct tg_sample smp = {0};
    struct tg_cand_sample c = {0};
    struct tg_decision d;
    uint64_t now = SEC(1000);
    uint64_t sys = 0;
    int ticks = 0;

    /*
     * 데몬이 밀려 샘플 간격이 500 ms로 늘어도 평균은 실제 경과 시간으로 나눈다.
     * 500 ms 동안 200 ms stall이면 40%다.
     */
    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    c.pid = 100;
    c.name = "A";
    c.mem_bytes = MIB(400);
    c.first_seen_ns = 0;
    c.is_protected = false;
    smp.cand = &c;
    smp.ncand = 1;
    smp.mem_available_bytes = MIB(50);
    smp.mem_total_bytes = MIB(1024);
    memset(&d, 0, sizeof(d));
    while (d.kind == TG_J_WATCHING || ticks == 0) {
        now += 2 * TICK_NS;
        sys += 200000;
        smp.now_ns = now;
        smp.sys_full_total_us = sys;
        d = tg_judge_tick(&s.j, &smp, &s.pol);
        ticks++;
        if (ticks > 100)
            break;
    }
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK_EQ_U64(d.sys_avg_x100, 4000);
}

/* ---------- io 경로 ---------- */

/* io 경로 시험용: memory full은 낮고(3%) io full이 높은 굳어진 livelock. X=40%, Z=50%, Y=10%, Y_io=5% */
static void sim_io_init(struct sim *s, uint32_t io_pct)
{
    sim_init(s, 1);
    s->io_on = true;
    s->io_tick_pct = io_pct;
    tg_judge_trigger(&s->j);
}

/* 예정 시각(250 ms 격자)보다 late_ns 늦게 찍힌 샘플. 다음 틱의 예정 시각은 밀리지 않는다. */
static struct tg_decision sim_tick_late(struct sim *s, uint32_t sys_pct, uint64_t late_ns)
{
    struct tg_decision d;

    s->now += late_ns;
    d = sim_tick(s, sys_pct);
    s->now -= late_ns;
    return d;
}

/*
 * 두 번째 틱만 1 ms 늦다. 41번째 샘플에서 시스템 윈도는 정확히 10초지만 후보 윈도는
 * 2번째 샘플부터라 1 ms 모자란다. 이 정도 흔들림으로 후보를 준비되지 않았다고 보면 안 된다.
 */
static void test_jitter_keeps_candidate_ready(void)
{
    struct sim s;
    struct tg_decision d;

    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    for (int i = 1; i <= 40; i++) {
        d = sim_tick_late(&s, 50, i == 2 ? 1000000 : 0);
        TG_CHECK(d.kind == TG_J_WATCHING); /* 윈도가 차기 전에는 결정하지 않는다 */
    }
    d = sim_tick_late(&s, 50, 0);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.reason == TG_R_NONE);
}

/*
 * 첫 틱만 1 ms 늦다. 41번째 샘플에서 후보 윈도는 찼지만 시스템 윈도가 1 ms 모자란다.
 * 이때는 건너뜀 로그도 없이 판단을 거르므로 로그만으로는 알 수 없다.
 */
static void test_jitter_keeps_system_window_full(void)
{
    struct sim s;
    struct tg_decision d;

    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    for (int i = 1; i <= 40; i++) {
        d = sim_tick_late(&s, 50, i == 1 ? 1000000 : 0);
        TG_CHECK(d.kind == TG_J_WATCHING);
    }
    d = sim_tick_late(&s, 50, 0);
    TG_CHECK(d.kind == TG_J_KILL);
}

/*
 * 틱이 0.5 us씩 번갈아 늦다. 샘플 간격을 us로 바꾸며 버린 나머지가 칸마다 쌓여 시스템 윈도의 합이
 * 계속 10초에 못 미치더라도, 종료 결정이 무기한 막히면 안 된다.
 */
static void test_submicro_jitter_does_not_block_forever(void)
{
    struct sim s;
    struct tg_decision d;
    bool killed = false;

    sim_init(&s, 1);
    tg_judge_trigger(&s.j);
    for (int i = 1; i <= 240 && !killed; i++) { /* 1분 */
        d = sim_tick_late(&s, 50, i % 2 == 0 ? 500 : 0);
        killed = d.kind == TG_J_KILL;
    }
    TG_CHECK(killed);
}

/*
 * 이슈 #7의 로그 재현: 시간당 상한에 걸린 채 틱이 1 ms씩 번갈아 늦다. 상황이 그대로이므로 건너뜀은
 * hourly_limit 한 번만 알려야 한다. no_candidate와 번갈아 나오면 안 된다.
 */
static void test_jitter_does_not_flap_skip_reason(void)
{
    struct sim s;
    struct tg_decision d;
    uint32_t hourly = 0;
    uint32_t other = 0;

    sim_init(&s, 1);
    for (uint32_t i = 0; i < s.cfg.max_kills_per_hour; i++)
        tg_policy_record_kill(&s.pol, s.now - SEC(s.cfg.cooldown_sec + 60));
    tg_judge_trigger(&s.j);
    for (int i = 1; i <= 120; i++) {
        d = sim_tick_late(&s, 50, i % 2 == 0 ? 1000000 : 0);
        TG_CHECK(d.kind != TG_J_KILL);
        if (d.kind == TG_J_SKIP && d.reason == TG_R_HOURLY_LIMIT)
            hourly++;
        else if (d.kind == TG_J_SKIP)
            other++;
    }
    TG_CHECK_EQ_U64(hourly, 1);
    TG_CHECK_EQ_U64(other, 0);
}

static void test_io_path_kills_when_memory_is_low(void)
{
    struct sim s;
    struct tg_decision d;

    sim_io_init(&s, 80);
    d = run_until(&s, 100, 3);
    TG_CHECK_EQ_U64(s.ticks, 41); /* memory 경로와 같은 최소 감지 지연 */
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.path == TG_PATH_IO);
    TG_CHECK_EQ_U64(d.sys_avg_x100, 300);
    TG_CHECK_EQ_U64(d.io_avg_x100, 8000);
}

static void test_memory_path_is_preferred(void)
{
    struct sim s;
    struct tg_decision d;

    sim_io_init(&s, 80);
    d = run_until(&s, 100, 50);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.path == TG_PATH_MEM); /* 둘 다 충족하면 기존 memory 경로로 기록한다 */
}

static void test_io_path_needs_lower_availability(void)
{
    struct sim s;
    struct tg_decision d;

    /* 가용 메모리 7%: memory 경로의 10% 보호선 이하이지만 io 경로의 5% 보호선보다 많다 */
    sim_io_init(&s, 80);
    s.avail = MIB(72);
    d = run_until(&s, 100, 3);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_MEM_AVAILABLE);
    TG_CHECK(d.path == TG_PATH_NONE);

    /* 같은 가용 메모리에서 memory full이 높으면 memory 경로로 종료한다 */
    sim_io_init(&s, 80);
    s.avail = MIB(72);
    d = run_until(&s, 100, 50);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.path == TG_PATH_MEM);
}

static void test_io_high_with_plenty_of_memory_does_not_kill(void)
{
    struct sim s;
    struct tg_decision d;

    /* 정상적인 대용량 I/O: io full은 높지만 가용 메모리가 충분하다 */
    sim_io_init(&s, 90);
    s.avail = MIB(500);
    d = run_until(&s, 100, 1);
    TG_CHECK(d.kind == TG_J_SKIP);
    TG_CHECK(d.reason == TG_R_MEM_AVAILABLE);
}

static void test_calm_needs_both_signals_low(void)
{
    struct sim s;
    struct tg_decision d;

    /* memory는 가라앉았지만 io가 Z/2(25%) 이상이면 관찰을 끝내지 않는다 */
    sim_io_init(&s, 30);
    d = run_until(&s, 100, 3);
    TG_CHECK(d.kind == TG_J_WATCHING);

    /* io도 가라앉으면 끝낸다 */
    sim_io_init(&s, 10);
    d = run_until(&s, 100, 3);
    TG_CHECK(d.kind == TG_J_IDLE);
    TG_CHECK(d.reason == TG_R_CALM);
}

static void test_io_path_can_be_turned_off(void)
{
    struct sim s;
    struct tg_decision d;

    sim_init(&s, 1);
    s.cfg.io_full_pct = 0;
    tg_judge_init(&s.j, &s.cfg);
    s.io_on = true;
    s.io_tick_pct = 90;
    tg_judge_trigger(&s.j);
    d = run_until(&s, 100, 3);
    TG_CHECK(d.kind == TG_J_IDLE); /* io를 보지 않으므로 memory 3%는 그냥 진정이다 */
    TG_CHECK(d.reason == TG_R_CALM);
    TG_CHECK_EQ_U64(d.io_avg_x100, 0);
}

static void test_io_sample_missing_is_ignored(void)
{
    struct sim s;
    struct tg_decision d;

    /* 설정은 켜져 있지만 샘플에 io 값이 없으면(io 압력 파일이 없음) 끈 것처럼 동작한다 */
    sim_io_init(&s, 90);
    s.io_on = false;
    d = run_until(&s, 100, 3);
    TG_CHECK(d.kind == TG_J_IDLE);
    TG_CHECK(d.reason == TG_R_CALM);
}

static void test_io_counter_reset(void)
{
    struct sim s;
    struct tg_decision d;

    sim_io_init(&s, 80);
    for (int i = 0; i < 20; i++)
        sim_tick(&s, 3);
    s.io_us = 0; /* 누적값이 줄었다. 그 칸은 0으로 보고 이후 증가분은 정상으로 센다 */
    d = run_until(&s, 100, 3);
    TG_CHECK(d.kind == TG_J_KILL);
    TG_CHECK(d.path == TG_PATH_IO);
}

static void test_names(void)
{
    TG_CHECK(strcmp(tg_judge_reason_name(TG_R_NO_CULPRIT), "no_culprit") == 0);
    TG_CHECK(strcmp(tg_judge_reason_name(TG_R_CALM), "calm") == 0);
    TG_CHECK(strcmp(tg_judge_reason_name(TG_R_GRACE), "grace") == 0);
    TG_CHECK(strcmp(tg_judge_reason_name(TG_R_NO_KILLABLE), "no_killable") == 0);
    TG_CHECK(strcmp(tg_judge_reason_name(TG_R_MEM_AVAILABLE), "mem_available") == 0);
    TG_CHECK(strcmp(tg_judge_kind_name(TG_J_KILL), "kill") == 0);
    TG_CHECK(strcmp(tg_judge_kind_name(TG_J_SKIP), "skip") == 0);
    TG_CHECK(strcmp(tg_judge_path_name(TG_PATH_IO), "io") == 0);
    TG_CHECK(strcmp(tg_judge_path_name(TG_PATH_MEM), "mem") == 0);
    TG_CHECK(strcmp(tg_judge_path_name(TG_PATH_NONE), "none") == 0);
}

int main(void)
{
    TG_RUN(test_idle_without_trigger);
    TG_RUN(test_sustained_thrash_kills);
    TG_RUN(test_short_burst_calm);
    TG_RUN(test_known_weakness_long_burst);
    TG_RUN(test_fluctuating_thrash_detected);
    TG_RUN(test_gradual_rise);
    TG_RUN(test_mem_available_guard);
    TG_RUN(test_mem_total_zero);
    TG_RUN(test_growing_beats_big);
    TG_RUN(test_larger_growth_wins);
    TG_RUN(test_growth_threshold);
    TG_RUN(test_size_tiebreak_and_order);
    TG_RUN(test_burst_uses_window_max);
    TG_RUN(test_huge_memory_not_saturated);
    TG_RUN(test_long_gap_discards_window);
    TG_RUN(test_no_culprit_then_found);
    TG_RUN(test_unkillable_is_not_ranked);
    TG_RUN(test_only_unkillable);
    TG_RUN(test_grace_wait_is_bounded);
    TG_RUN(test_grace_excludes_candidate);
    TG_RUN(test_grace_top_holds_others);
    TG_RUN(test_late_entrant_holds_before_window_full);
    TG_RUN(test_policy_blocks);
    TG_RUN(test_counter_reset);
    TG_RUN(test_gap_equal_to_window_discards_old);
    TG_RUN(test_short_gap_keeps_recent_data);
    TG_RUN(test_straddling_gap_is_conservative);
    TG_RUN(test_stale_candidate_peak_is_ignored);
    TG_RUN(test_reused_pid_restarts_window);
    TG_RUN(test_candidate_disappears);
    TG_RUN(test_unread_candidate_uses_history);
    TG_RUN(test_irregular_interval);
    TG_RUN(test_jitter_keeps_candidate_ready);
    TG_RUN(test_jitter_keeps_system_window_full);
    TG_RUN(test_submicro_jitter_does_not_block_forever);
    TG_RUN(test_jitter_does_not_flap_skip_reason);
    TG_RUN(test_io_path_kills_when_memory_is_low);
    TG_RUN(test_memory_path_is_preferred);
    TG_RUN(test_io_path_needs_lower_availability);
    TG_RUN(test_io_high_with_plenty_of_memory_does_not_kill);
    TG_RUN(test_calm_needs_both_signals_low);
    TG_RUN(test_io_path_can_be_turned_off);
    TG_RUN(test_io_sample_missing_is_ignored);
    TG_RUN(test_io_counter_reset);
    TG_RUN(test_names);
    return tg_test_finish();
}
