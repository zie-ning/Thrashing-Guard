/*
 * test_engine.c - 샘플 수집, 엔진, 이벤트 루프 단위 테스트
 *
 * 가짜 /proc과 가짜 cgroup 디렉터리를 임시 폴더에 만들고, 틱 시각을 직접 넘겨서 실제 시계 없이 동작을
 * 확인한다. 설정은 윈도 1초(4칸), 틱 250 ms로 줄여 쓴다. 후보 A와 B는 잠든 자식이라 실제로 종료된다.
 * 종료해도 가짜 status는 그대로이므로, 신호를 보냈는데 아직 끝나지 않은 프로세스처럼 보인다.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "engine.h"
#include "fakeproc.h"
#include "fault.h"
#include "loop.h"
#include "mono.h"

#define MIB(x) ((uint64_t)(x) << 20)
#define TICK_NS 250000000ull
#define T0 (1000ull * 1000000000ull)
#define FULL60_US 150000ull /* 250 ms 중 60% */

static char root[64];
static char psi_path[128];
static char io_path[128];
static bool use_io; /* env_up_with가 io 압력 파일을 엔진에 넘긴다 */
static uint64_t io_us;
static uint32_t io_cfg_pct = 50; /* 설정의 io_full_pct */
static bool io_file_exists = true; /* false면 env_up_with가 io 압력 파일을 만들지 않는다 */
static char mem_path[128];
static char fake_proc[128];
static char cg_dir[128];
static pid_t pa; /* 후보 A */
static pid_t pb; /* 후보 B */
static int sig_fd = -1;

/* ---------- 시험용 로그 출력 ---------- */

static char logbuf[1 << 16];
static size_t loglen;

static int test_sink(void *ctx, const char *buf, size_t len)
{
    (void)ctx;
    if (loglen + len < sizeof(logbuf)) {
        memcpy(logbuf + loglen, buf, len);
        loglen += len;
        logbuf[loglen] = '\0';
    }
    return 0;
}

/* ---------- 가짜 파일 ---------- */

static void set_full(uint64_t total_us)
{
    char s[256];

    snprintf(s, sizeof(s),
             "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
             "full avg10=0.00 avg60=0.00 avg300=0.00 total=%llu\n",
             (unsigned long long)total_us);
    fp_write(psi_path, s);
}

static void set_io(uint64_t total_us)
{
    char s[256];

    snprintf(s, sizeof(s),
             "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
             "full avg10=0.00 avg60=0.00 avg300=0.00 total=%llu\n",
             (unsigned long long)total_us);
    fp_write(io_path, s);
}

static void set_avail_kib(uint64_t kib)
{
    char s[256];

    snprintf(s, sizeof(s),
             "MemTotal:        1048576 kB\nMemFree:          100000 kB\n"
             "MemAvailable:    %llu kB\n",
             (unsigned long long)kib);
    fp_write(mem_path, s);
}

static void set_mem(pid_t p, uint64_t bytes)
{
    fp_status(fake_proc, p, p == pa ? "A" : "B", (long)(bytes / 1024));
}

/* 로그에 이 후보를 종료했다는 줄이 있는가 */
static bool logged_kill(const char *name, pid_t p, int dry, const char *rest)
{
    char want[160];

    snprintf(want, sizeof(want), "judge kill cand=%s pid=%ld unit=%s.service dry_run=%d result=%s", name, (long)p,
             name, dry, rest);
    return strstr(logbuf, want) != NULL;
}

/* ---------- 시험 환경 ---------- */

static struct tg_config cfg;
static struct tg_log lg;
static struct tg_scanner sc;
static struct tg_engine eng;
static uint64_t now_ns;
static uint64_t full_us;
static bool env_up;

/* A는 400 MiB, B는 50 MiB(자격 미달), 여유 메모리는 4.9%. 시스템 압력 누적은 0에서 시작한다. */
static void env_up_with(bool dry_run)
{
    struct tg_log_opts o;

    fp_run("rm -rf '%s'/cg '%s'/proc", root, root);
    TG_CHECK(mkdir(fake_proc, 0700) == 0 && mkdir(cg_dir, 0700) == 0);
    pa = fp_spawn();
    pb = fp_spawn();
    fp_proc(fake_proc, pa, "A", 400 * 1024, "/system.slice/A.service", 0);
    fp_proc(fake_proc, pb, "B", 50 * 1024, "/system.slice/B.service", 0);
    fp_cg(cg_dir, "system.slice/A.service", "");
    fp_cg(cg_dir, "system.slice/B.service", "");
    full_us = 0;
    set_full(full_us);
    io_us = 0;
    if (io_file_exists)
        set_io(io_us);
    set_avail_kib(50 * 1024);

    tg_config_defaults(&cfg);
    cfg.sustain_sec = 1;
    cfg.sample_interval_ms = 250;
    cfg.dry_run = dry_run;
    cfg.io_full_pct = io_cfg_pct;
    cfg.startup_grace_sec = 0; /* 유예는 test_judge에서 가짜 시각으로 확인한다 */

    loglen = 0;
    logbuf[0] = '\0';
    memset(&o, 0, sizeof(o));
    o.nslots = 64;
    o.sink = test_sink;
    TG_CHECK(tg_log_open(&lg, &o) == 0);
    TG_CHECK(tg_scanner_start(&sc, fake_proc, &FP_NO_EXTRA, 0, 60000) == 0);
    TG_CHECK(tg_engine_init(&eng, &cfg, &lg, &sc, psi_path, use_io ? io_path : NULL, mem_path, fake_proc,
                            cg_dir) == 0);
    now_ns = tg_now_ns(); /* 후보의 발견 시각(실제 단조 시계)과 같은 시계를 쓴다 */
    env_up = true;
}

/* 로그를 모두 내보낸 뒤 정리한다. 이후 logbuf를 읽는다. */
static void env_down(void)
{
    if (!env_up)
        return;
    tg_engine_close(&eng);
    tg_scanner_stop(&sc);
    tg_log_stop(&lg);
    fp_reap(pa);
    fp_reap(pb);
    env_up = false;
}

/* 관찰이 시작될 때 깨운 스캔이 끝나기를 기다린다. 시험의 틱은 실제 시간보다 빨리 흐르기 때문이다. */
static bool wait_checked(void)
{
    struct timespec ts = {0, 5 * 1000000L};

    for (int i = 0; i < 1000; i++) {
        bool ok = tg_scanner_checked(&sc, tg_scanner_acquire(&sc));

        tg_scanner_release(&sc);
        if (ok)
            return true;
        nanosleep(&ts, NULL);
    }
    return false;
}

/* 관찰을 시작하고 그 관찰의 스캔이 끝날 때까지 기다린다 */
static void trigger(void)
{
    tg_engine_trigger(&eng, now_ns);
    TG_CHECK(wait_checked());
}

/* 압력을 주며 틱을 n번 돌린다. pressure_us는 한 틱에 늘어나는 full 누적(us). */
static void ticks(int n, uint64_t pressure_us)
{
    for (int i = 0; i < n; i++) {
        full_us += pressure_us;
        set_full(full_us);
        tg_engine_tick(&eng, now_ns);
        now_ns += TICK_NS;
    }
}

/* ---------- 샘플 수집 ---------- */

/* memory full과 io full을 함께 올리며 틱을 n번 돌린다. 인자는 한 틱에 늘어나는 누적(us). */
static void io_ticks(int n, uint64_t mem_add_us, uint64_t io_add_us)
{
    for (int i = 0; i < n; i++) {
        full_us += mem_add_us;
        io_us += io_add_us;
        set_full(full_us);
        set_io(io_us);
        tg_engine_tick(&eng, now_ns);
        now_ns += TICK_NS;
    }
}

/* 굳어진 livelock: memory full 1%, io full 80%, 가용 메모리 4.9%. io 경로가 종료를 결정한다. */
static void test_io_path_decides(void)
{
    use_io = true;
    env_up_with(true);
    trigger();
    io_ticks(6, 2500, 200000);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 1);
    env_down();
    use_io = false;
    TG_CHECK(logged_kill("A", pa, 1, "0"));
    TG_CHECK(strstr(logbuf, "judge cause path=io") != NULL);
    TG_CHECK(strstr(logbuf, "io_avg_x100=") != NULL);
}

/* io 경로를 엔진에 넘기지 않으면(설정 0이거나 파일이 없음) io만 높은 상황은 진정으로 끝난다 */
static void test_io_path_absent(void)
{
    use_io = false;
    env_up_with(true);
    trigger();
    io_ticks(8, 2500, 200000);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 0);
    TG_CHECK(!tg_engine_watching(&eng));
    env_down();
    TG_CHECK(strstr(logbuf, "judge calm") != NULL);

    /* 설정 io_full_pct=0이면 io 압력 파일을 열지 않는다 */
    use_io = true;
    io_cfg_pct = 0;
    env_up_with(true);
    TG_CHECK(eng.reader.io_fd < 0);
    trigger();
    io_ticks(8, 2500, 200000);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 0);
    env_down();
    io_cfg_pct = 50;
    use_io = false;
}

static void test_io_file_missing_disables_io_path(void)
{
    char saved[128];

    snprintf(saved, sizeof(saved), "%s", io_path);
    snprintf(io_path, sizeof(io_path), "%s/does_not_exist", root);
    use_io = true;
    io_file_exists = false;
    env_up_with(true);
    TG_CHECK(eng.reader.io_fd < 0);
    TG_CHECK_EQ_U64(eng.judge.io_pct, 0);
    trigger();
    io_ticks(8, 2500, 200000);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 0); /* io 경로 없이 memory 1%라 진정 */
    env_down();
    use_io = false;
    io_file_exists = true;
    snprintf(io_path, sizeof(io_path), "%s", saved);
}

/* 정상적인 대용량 I/O: io full은 높지만 가용 메모리가 충분하면 종료하지 않는다 */
static void test_io_high_with_plenty_of_memory(void)
{
    use_io = true;
    env_up_with(true);
    set_avail_kib(500 * 1024);
    trigger();
    io_ticks(8, 2500, 200000);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 0);
    env_down();
    use_io = false;
    TG_CHECK(strstr(logbuf, "judge skip reason=mem_available") != NULL);
}

static void test_sample_collect(void)
{
    struct tg_reader r;
    static struct tg_sample_buf sb;
    const struct tg_targets *t;

    env_up_with(true);
    trigger(); /* 스캔을 한 번 돌려 표를 채운다 */
    TG_CHECK(tg_reader_open(&r, psi_path, NULL, mem_path) == 0);
    t = tg_scanner_acquire(&sc);
    TG_CHECK(tg_sample_collect(&r, t, 5, &sb) == 0);
    TG_CHECK_EQ_U64(sb.s.ncand, 2);
    TG_CHECK_EQ_U64(sb.s.mem_total_bytes, MIB(1024));
    TG_CHECK_EQ_U64(sb.s.mem_available_bytes, MIB(50));
    TG_CHECK_EQ_U64(sb.s.sys_full_total_us, 0);
    TG_CHECK_EQ_U64(sb.s.now_ns, 5);
    TG_CHECK_EQ_U64(sb.read_failed, 0);
    {
        uint64_t total = 0;

        for (uint32_t i = 0; i < sb.s.ncand; i++)
            total += sb.cand[i].mem_bytes;
        TG_CHECK_EQ_U64(total, MIB(450));
    }
    tg_scanner_release(&sc);

    /* 읽을 수 없는 후보는 빼지 않고 unread로 넘긴다 */
    t = tg_scanner_acquire(&sc);
    fault_on(FAULT_PREAD, tg_targets_find(t, (uint64_t)pb)->status_fd, NULL, EIO);
    TG_CHECK(tg_sample_collect(&r, t, 6, &sb) == 0);
    fault_off();
    TG_CHECK_EQ_U64(sb.s.ncand, 2);
    TG_CHECK_EQ_U64(sb.read_failed, 1);
    for (uint32_t i = 0; i < sb.s.ncand; i++)
        TG_CHECK(sb.cand[i].unread == (sb.cand[i].pid == (uint64_t)pb));

    /* 익명 메모리가 없어진 것은 끝난 것이다 */
    fp_status(fake_proc, pb, "B", -1);
    TG_CHECK(tg_sample_collect(&r, t, 6, &sb) == 0);
    TG_CHECK_EQ_U64(sb.s.ncand, 1);
    TG_CHECK_EQ_U64(sb.read_failed, 0);
    tg_scanner_release(&sc);

    /* 시스템 값이 이상하면 실패한다 */
    fp_write(mem_path, "MemTotal: 1048576 kB\n");
    t = tg_scanner_acquire(&sc);
    TG_CHECK(tg_sample_collect(&r, t, 7, &sb) == -EINVAL);
    tg_scanner_release(&sc);
    fp_write(psi_path, "garbage\n");
    set_avail_kib(1);
    t = tg_scanner_acquire(&sc);
    TG_CHECK(tg_sample_collect(&r, t, 8, &sb) != 0);
    tg_scanner_release(&sc);

    tg_reader_close(&r);
    env_down();
}

/* ---------- 엔진 ---------- */

static void test_trigger_schedule(void)
{
    env_up_with(true);
    TG_CHECK(!tg_engine_watching(&eng));
    tg_engine_tick(&eng, now_ns); /* 관찰 중이 아니면 무시 */
    TG_CHECK_EQ_U64(eng.st.ticks, 0);

    trigger();
    TG_CHECK(tg_engine_watching(&eng));
    TG_CHECK_EQ_U64(tg_engine_deadline(&eng), now_ns); /* 첫 틱은 바로 */
    tg_engine_trigger(&eng, now_ns + 1); /* 관찰 중 트리거는 무시 */
    TG_CHECK_EQ_U64(eng.st.triggers, 1);

    tg_engine_tick(&eng, now_ns);
    TG_CHECK_EQ_U64(tg_engine_deadline(&eng), now_ns + TICK_NS);
    env_down();
}

static void test_calm(void)
{
    env_up_with(true);
    trigger();
    ticks(5, 0); /* 기준점 1 + 윈도 4칸. 압력 0이라 진정 */
    TG_CHECK(!tg_engine_watching(&eng));
    TG_CHECK_EQ_U64(eng.st.calms, 1);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 0);
    env_down();
    TG_CHECK(strstr(logbuf, "judge calm") != NULL);
    TG_CHECK(strstr(logbuf, "trigger watch start") != NULL);
}

static void test_dry_run_kill(void)
{
    env_up_with(true);
    set_mem(pb, MIB(300));
    trigger();
    ticks(5, FULL60_US);
    /* 실제로 풀리지 않으므로 다음 후보로 이어 가지 않고 끝낸다 */
    TG_CHECK(!tg_engine_watching(&eng));
    TG_CHECK_EQ_U64(eng.st.dry_kills, 1);
    TG_CHECK_EQ_U64(eng.st.kills, 0);

    /* 가상 종료도 쿨다운을 소모한다: 다음 관찰은 쿨다운으로 건너뛴다 */
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 1);
    TG_CHECK_EQ_U64(eng.st.skips, 1);
    TG_CHECK(tg_engine_watching(&eng)); /* 쿨다운이 끝나기를 기다리며 계속 관찰 */
    TG_CHECK(!fp_dead(pa, 100) && !fp_dead(pb, 0));
    env_down();

    TG_CHECK(logged_kill("A", pa, 1, "0 scope=process check_us="));
    TG_CHECK(strstr(logbuf, "judge cause path=mem") != NULL);
    TG_CHECK(strstr(logbuf, "growing=0") != NULL);
    TG_CHECK(strstr(logbuf, "judge cand name=A") != NULL);
    TG_CHECK(strstr(logbuf, "judge cand name=B") != NULL);
    TG_CHECK(strstr(logbuf, "judge skip reason=cooldown") != NULL);
}

/* 원인 하나만 종료하고, 새 윈도로 다시 본다. 풀리면 쿨다운을 지킨다 */
static void test_kill_then_calm(void)
{
    env_up_with(false);
    set_mem(pb, MIB(300));
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 0);
    TG_CHECK_EQ_U64(eng.policy.count, 1);
    TG_CHECK(fp_dead(pa, 5000));
    TG_CHECK(tg_engine_watching(&eng));

    ticks(5, 0);
    TG_CHECK(!tg_engine_watching(&eng));
    TG_CHECK_EQ_U64(eng.st.calms, 1);
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    TG_CHECK(!fp_dead(pb, 100));
    env_down();
    TG_CHECK(logged_kill("A", pa, 0, "0 scope=process"));
    TG_CHECK(strstr(logbuf, "judge skip reason=cooldown") != NULL);
}

/* 종료했는데도 스래싱이 이어지면 쿨다운 없이 다음 후보를 종료한다. 끝나지 않은 A를 다시 고르지 않는다 */
static void test_kill_continues_while_thrashing(void)
{
    env_up_with(false);
    set_mem(pb, MIB(300));
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    ticks(4, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1); /* 새 윈도가 차기 전에는 정하지 않는다 */
    ticks(1, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 2);
    TG_CHECK_EQ_U64(eng.policy.count, 2);
    TG_CHECK(fp_dead(pa, 5000) && fp_dead(pb, 5000));

    ticks(10, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 2);
    TG_CHECK(tg_engine_watching(&eng));
    env_down();
    TG_CHECK(strstr(logbuf, "judge skip reason=no_killable") != NULL);
    TG_CHECK(strstr(logbuf, "killed=1") != NULL);
}

/* 종료 뒤 여유 메모리가 생겼다면 풀린 것이다. 같은 관찰에서 다시 나빠져도 쿨다운을 지킨다 */
static void test_relief_restores_cooldown(void)
{
    env_up_with(false);
    set_mem(pb, MIB(300));
    trigger();
    ticks(5, FULL60_US);
    set_avail_kib(400 * 1024);
    ticks(5, FULL60_US);
    set_avail_kib(50 * 1024);
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    TG_CHECK(!fp_dead(pb, 100));
    env_down();
    TG_CHECK(strstr(logbuf, "judge skip reason=cooldown") != NULL);
}

/* 이어서 종료할 때도 시간당 상한은 지킨다 */
static void test_hourly_limit_while_thrashing(void)
{
    env_up_with(false);
    set_mem(pb, MIB(300));
    tg_policy_init(&eng.policy, cfg.cooldown_sec, 1);
    trigger();
    ticks(12, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    TG_CHECK(!fp_dead(pb, 100));
    env_down();
    TG_CHECK(strstr(logbuf, "judge skip reason=hourly_limit") != NULL);
}

static void test_kill_failure_keeps_policy(void)
{
    env_up_with(false);
    trigger();
    fault_on(FAULT_SIGNAL, -1, NULL, EPERM);
    ticks(5, FULL60_US);
    fault_off();
    TG_CHECK_EQ_U64(eng.st.kill_errors, 1);
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    TG_CHECK_EQ_U64(eng.policy.count, 0);
    TG_CHECK(!tg_engine_watching(&eng));

    /* 실패는 쿨다운을 소모하지 않으므로 다음 관찰에서 바로 종료한다 */
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    TG_CHECK(fp_dead(pa, 5000));
    env_down();
    TG_CHECK(logged_kill("A", pa, 0, "-1 scope=process"));
}

/*
 * 종료하려는 순간 A가 스스로 끝났다. 메모리가 이미 풀렸을 수 있으므로 B를 대신 종료하지 않고 새 윈도로
 * 다시 본다. 정책에도 세지 않는다.
 */
static void test_gone_at_kill(void)
{
    env_up_with(false);
    set_mem(pb, MIB(300));
    trigger();
    fault_on(FAULT_SIGNAL, -1, NULL, ESRCH);
    ticks(5, FULL60_US);
    fault_off();
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    TG_CHECK_EQ_U64(eng.st.kill_errors, 0);
    TG_CHECK_EQ_U64(eng.policy.count, 0);
    TG_CHECK(tg_engine_watching(&eng));
    ticks(5, 0);
    TG_CHECK(!tg_engine_watching(&eng));
    TG_CHECK(!fp_dead(pb, 100));
    env_down();
    TG_CHECK(strstr(logbuf, "judge skip reason=gone cand=A") != NULL);
}

/* p의 크기 읽기를 err로 실패시킨다. err가 0이면 다시 성공하게 한다 */
static void fail_reads(pid_t p, int err)
{
    const struct tg_target *t = tg_targets_find(tg_scanner_acquire(&sc), (uint64_t)p);

    TG_CHECK(t != NULL);
    if (err != 0 && t != NULL)
        fault_on(FAULT_PREAD, t->status_fd, NULL, err);
    else
        fault_off();
    tg_scanner_release(&sc);
}

/* 끝난 것과 살아 있는 것을 확인한다. 죽은 쪽을 먼저 기다리면 다른 쪽을 짧게 봐도 된다 */
static void check_killed(bool a_killed, bool b_killed)
{
    TG_CHECK(fp_dead(pa, a_killed ? 5000 : 50) == a_killed);
    TG_CHECK(fp_dead(pb, b_killed ? 5000 : 50) == b_killed);
}

/* 원인 A(400 MiB)를 한 틱 못 읽어도 무고한 B(300 MiB)를 대신 종료하지 않는다. 종료가 늦어지지도 않는다 */
static void test_read_failure_keeps_culprit(void)
{
    for (int at = 0; at < 5; at++) {
        env_up_with(false);
        set_mem(pb, MIB(300));
        trigger();
        for (int i = 0; i < 5; i++) {
            fail_reads(pa, i == at ? ENOMEM : 0);
            ticks(1, FULL60_US);
        }
        fail_reads(pa, 0);
        TG_CHECK_EQ_U64(eng.st.kills, 1);
        TG_CHECK_EQ_U64(eng.st.cand_read_errors, 1);
        check_killed(true, false);
        env_down();
    }
}

/* 윈도보다 오래 못 읽으면 판단할 기록이 없으므로 후보에서 빠진다. 다음 후보로 넘어가 종료가 끝없이 밀리지 않는다 */
static void test_long_read_failure_moves_on(void)
{
    env_up_with(false);
    set_mem(pb, MIB(300));
    set_avail_kib(600 * 1024); /* 기록이 낡을 때까지는 종료하지 않게 한다 */
    trigger();
    ticks(5, FULL60_US);
    fail_reads(pa, EIO);
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    set_avail_kib(50 * 1024);
    ticks(1, FULL60_US);
    fail_reads(pa, 0);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    check_killed(false, true);
    env_down();
}

/* 끝난 프로세스(ESRCH)면 옛 기록으로 붙잡지 않고 바로 뺀다 */
static void test_gone_candidate_is_dropped(void)
{
    env_up_with(false);
    set_mem(pb, MIB(300));
    trigger();
    ticks(3, FULL60_US);
    fail_reads(pa, ESRCH);
    ticks(2, FULL60_US);
    fail_reads(pa, 0);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    TG_CHECK_EQ_U64(eng.st.cand_read_errors, 0);
    check_killed(false, true);
    env_down();
}

/*
 * 스캔이 원인 A를 열지 못했다. A가 표에 없다고 해서 바로 B를 종료하지 않는다. 다만 윈도 길이만큼
 * 기다려도 열리지 않으면 표에 있는 후보로 판단한다(종료가 끝없이 밀리지 않게).
 */
static void test_scan_open_failure_holds_then_moves_on(void)
{
    uint64_t since;
    char path[64];

    env_up_with(false);
    set_mem(pb, MIB(300));
    snprintf(path, sizeof(path), "%ld/status", (long)pa);
    fault_on(FAULT_OPENAT, -1, path, ENOMEM);
    trigger();
    fault_off();
    /*
     * 보류는 스캔 스레드가 실제 시계로 적은 시각부터 센다. 스캔이 늦게 시작돼도 결과가 같도록
     * 여섯 번째 틱이 만료 시각에 오게 맞춘다. 다섯 번째 틱은 보류가 없으면 종료했을 때다.
     */
    since = tg_scanner_acquire(&sc)->incomplete_ns;
    tg_scanner_release(&sc);
    TG_CHECK(since != 0);
    now_ns = since + cfg.sustain_sec * 1000000000ull - 5 * TICK_NS;
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    ticks(1, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    check_killed(false, true);
    env_down();
    TG_CHECK(strstr(logbuf, "judge skip reason=targets_stale") != NULL);
}

static void test_mem_available_guard(void)
{
    env_up_with(false);
    set_avail_kib(600 * 1024); /* 여유가 충분하다 */
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    TG_CHECK_EQ_U64(eng.st.skips, 1);
    TG_CHECK(tg_engine_watching(&eng));
    env_down();
    TG_CHECK(strstr(logbuf, "judge skip reason=mem_available") != NULL);
}

static void test_growth_is_chosen(void)
{
    env_up_with(true);
    trigger();
    /* A는 400 MiB로 가만히 있고 B는 윈도 안에서 50 MiB에서 200 MiB로 늘어난다 */
    for (int i = 0; i < 5; i++) {
        set_mem(pb, MIB(50) + MIB(40) * (uint64_t)i);
        ticks(1, FULL60_US);
    }
    TG_CHECK_EQ_U64(eng.st.dry_kills, 1);
    env_down();
    TG_CHECK(strstr(logbuf, "judge kill cand=B") != NULL);
    TG_CHECK(strstr(logbuf, "growing=1") != NULL);
}

static void test_targets_full_is_reported(void)
{
    pid_t extra[34];

    env_up_with(true);
    for (int i = 0; i < 34; i++) {
        extra[i] = fp_spawn();
        fp_proc(fake_proc, extra[i], "X", 1024, "/x.service", 0);
    }
    trigger();
    ticks(2, 0);
    ticks(1, 0); /* 같은 관찰에서는 한 번만 알린다 */
    env_down();
    for (int i = 0; i < 34; i++)
        fp_reap(extra[i]);
    TG_CHECK(strstr(logbuf, "targets full max=32 skipped=4") != NULL);
    TG_CHECK(strstr(strstr(logbuf, "targets full") + 1, "targets full") == NULL);
}

static void test_size_threshold_follows_mem_total(void)
{
    struct timespec ts = {0, 5 * 1000000L};
    uint32_t n = 0;

    env_up_with(true);
    tg_scanner_stop(&sc);
    /* 시작 때 계산한 기준이 지금의 MemTotal에 비해 너무 크면 표가 비어 있다 */
    TG_CHECK(tg_scanner_start(&sc, fake_proc, &FP_NO_EXTRA, UINT64_MAX, 10) == 0);
    trigger();
    ticks(1, 0); /* 엔진이 MemTotal을 읽어 기준을 고친다 */
    for (int i = 0; i < 400 && n == 0; i++) {
        nanosleep(&ts, NULL);
        n = tg_scanner_acquire(&sc)->n;
        tg_scanner_release(&sc);
    }
    TG_CHECK(n > 0);
    env_down();
}

/* 가장 큰 원인이 보호 대상이면 다음 후보를 종료한다. 없으면 아무것도 종료하지 않고 로그만 남긴다 */
static void test_protected_culprit(void)
{
    for (int variant = 0; variant < 5; variant++) {
        bool has_next = variant != 3;

        env_up_with(false);
        if (has_next)
            set_mem(pb, MIB(300));
        if (variant == 1) {
            fp_adj(fake_proc, pa, -1000);
        } else if (variant == 2 || variant == 4) {
            struct tg_protect_extra extra = {cfg.protect_match, cfg.protect_name};

            /* 스캔 스레드의 명단은 시작할 때 복사하므로 다시 켠다 */
            if (variant == 2)
                snprintf(cfg.protect_match, sizeof(cfg.protect_match), "%s", "A.service");
            else
                snprintf(cfg.protect_name, sizeof(cfg.protect_name), "%s", "A");
            tg_scanner_stop(&sc);
            TG_CHECK(tg_scanner_start(&sc, fake_proc, &extra, 0, 60000) == 0);
        } else {
            fp_cgroup(fake_proc, pa, "/system.slice/ssh.service");
        }
        trigger();
        ticks(5, FULL60_US);
        TG_CHECK_EQ_U64(eng.st.kills, has_next ? 1 : 0);
        TG_CHECK(tg_engine_watching(&eng));
        check_killed(false, has_next);
        env_down();
        TG_CHECK(strstr(logbuf, "protected=1") != NULL);
        TG_CHECK((strstr(logbuf, "judge skip reason=no_killable") != NULL) == !has_next);
    }
}

/* 종료 직전에 확인한 것이 스캔 결과보다 우선한다. 확인하지 못하면 종료하지 않는다 */
static void test_protection_is_rechecked(void)
{
    static const char *const reasons[] = {"reason=protected cand=A", "reason=unverified cand=A",
                                          "reason=unverified cand=A", "reason=protected cand=A"};

    for (int variant = 0; variant < 4; variant++) {
        char p[256];

        env_up_with(false);
        set_mem(pb, MIB(300));
        trigger();
        snprintf(p, sizeof(p), "%s/%ld/cgroup", fake_proc, (long)pa);
        if (variant == 0)
            fp_cgroup(fake_proc, pa, "/system.slice/ssh.service");
        else if (variant == 1)
            fp_adj(fake_proc, pa, 999999); /* 읽을 수 없는 값 */
        else if (variant == 3)
            snprintf(cfg.protect_name, sizeof(cfg.protect_name), "%s", "A"); /* 스캔은 이 명단 없이 끝났다 */
        else
            TG_CHECK(unlink(p) == 0); /* 살아 있는데 소속을 알 수 없다 */
        ticks(5, FULL60_US);
        TG_CHECK_EQ_U64(eng.st.kills, 1);
        check_killed(false, true);
        env_down();
        TG_CHECK(strstr(logbuf, reasons[variant]) != NULL);
        TG_CHECK(logged_kill("B", pb, 0, "0 scope=process"));
    }
}

/* memory.oom.group으로 묶인 cgroup은 통째로, 안에 보호 대상이 있거나 확인하지 못하면 하나만 종료한다 */
static void test_oom_group(void)
{
    static const char *const want[] = {"0 scope=group check_us=", "0 scope=process why=group_protected",
                                       "0 scope=process why=group_unverified", "0 scope=process why=group_kill_failed",
                                       "0 scope=group check_us="};

    for (int variant = 0; variant < 5; variant++) {
        bool whole = variant == 0;
        bool dry = variant == 4;
        char dir[256];
        char p[300];
        char v[64];
        char k[8] = "";
        int fd;

        env_up_with(dry);
        snprintf(dir, sizeof(dir), "%s/system.slice/A.service", cg_dir);
        snprintf(v, sizeof(v), "%ld\n%ld\n", (long)pa, (long)pb); /* B는 A의 작은 동료다 */
        fp_cg(cg_dir, "system.slice/A.service", v);
        fp_cgroup(fake_proc, pb, "/system.slice/A.service");
        snprintf(p, sizeof(p), "%s/memory.oom.group", dir);
        fp_write(p, "1\n");
        snprintf(p, sizeof(p), "%s/cgroup.kill", dir);
        if (variant != 3)
            fp_write(p, "");
        if (variant == 1)
            fp_adj(fake_proc, pb, -1000);
        if (variant == 2)
            eng.check_budget_ns = 0;
        trigger();
        ticks(5, FULL60_US);
        TG_CHECK_EQ_U64(eng.st.kills, dry ? 0 : 1);
        TG_CHECK_EQ_U64(eng.st.group_kills, whole || dry ? 1 : 0);
        TG_CHECK_EQ_U64(eng.policy.count, 1);
        /* 가짜 cgroup.kill은 아무도 죽이지 않는다. 묶음이면 신호 대신 여기에 쓴 것을 확인한다 */
        check_killed(!whole && !dry, false);
        fd = open(p, O_RDONLY);
        if (fd >= 0) {
            TG_CHECK(read(fd, k, sizeof(k) - 1) >= 0);
            close(fd);
        }
        TG_CHECK(strcmp(k, whole ? "1" : "") == 0);
        env_down();
        TG_CHECK(logged_kill("A", pa, dry, want[variant]));
    }
}

/* 1등 A를 직전 확인에서 뺐고 남은 B는 유예 중이다. 관찰을 끝내지 않고 기다렸다가 유예가 끝나면 종료한다 */
static void test_holds_for_grace_candidate(void)
{
    struct tg_targets *cur;
    char *first;

    env_up_with(false);
    set_mem(pb, MIB(200));
    eng.judge.grace_sec = 30;
    trigger();
    fp_cgroup(fake_proc, pa, "/system.slice/ssh.service");
    cur = &sc.tbl[atomic_load(&sc.current)];
    for (uint32_t i = 0; i < cur->n; i++) {
        if (cur->t[i].pid == (uint64_t)pa)
            cur->t[i].first_seen_ns = 0; /* A만 유예가 없다. 스캔 간격이 1분이라 스캔 스레드는 쉬고 있다 */
    }
    ticks(12, FULL60_US);
    TG_CHECK(tg_engine_watching(&eng));
    TG_CHECK_EQ_U64(eng.st.kills, 0);

    eng.judge.grace_sec = 0; /* B의 유예가 끝났다 */
    ticks(1, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    check_killed(false, true);
    env_down();
    first = strstr(logbuf, "reason=protected cand=A");
    TG_CHECK(first != NULL && strstr(first + 1, "reason=protected cand=A") == NULL);
    first = strstr(logbuf, "judge skip reason=grace");
    TG_CHECK(first != NULL && strstr(first + 1, "judge skip reason=grace") == NULL);
}

/* 지난 관찰의 표가 있어도, 이번 관찰의 스캔이 끝나지 못하면 종료하지 않는다 */
static void test_kill_waits_for_this_watch_scan(void)
{
    int saved;
    int null_fd = open("/dev/null", O_RDONLY);

    env_up_with(false);
    trigger();
    ticks(5, 0); /* 첫 관찰은 진정으로 끝난다. 표는 남는다 */
    TG_CHECK(!tg_engine_watching(&eng));
    /* 스캔이 읽는 폴더를 폴더가 아닌 것으로 바꿔 실패시킨다 */
    saved = dup(sc.proc_fd);
    TG_CHECK(saved >= 0 && dup2(null_fd, sc.proc_fd) >= 0);
    tg_engine_trigger(&eng, now_ns);
    for (int i = 0; i < 500 && atomic_load(&sc.scan_errors) == 0; i++)
        usleep(10000);
    TG_CHECK_EQ_U64(atomic_load(&sc.scan_errors), 1);
    ticks(6, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    TG_CHECK_EQ_U64(eng.st.skips, 1);
    TG_CHECK(tg_engine_watching(&eng)); /* 포기하지 않고 계속 지켜본다 */

    /* 스캔이 끝나면 샘플을 다시 모으지 않고 바로 종료한다 */
    TG_CHECK(dup2(saved, sc.proc_fd) >= 0);
    tg_scanner_watch(&sc, true); /* 시험의 스캔 간격이 길어 재시도를 앞당긴다 */
    TG_CHECK(wait_checked());
    ticks(1, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    env_down();
    close(saved);
    close(null_fd);
    TG_CHECK(strstr(logbuf, "judge skip reason=targets_stale") != NULL);
}

static void test_late_tick(void)
{
    env_up_with(true);
    trigger();
    ticks(1, 0);
    /*
     * 예정보다 3틱 늦게 도착한다. 공백 동안 압력이 있었다(윈도 평균이 관찰 유지 구간인 7%: X/2=5% 이상, X=10% 미만).
     * 압력이 없었다면 공백 한 칸이 윈도를 채워 곧바로 진정으로 판단한다.
     */
    now_ns += 3 * TICK_NS;
    full_us += 70000;
    set_full(full_us);
    tg_engine_tick(&eng, now_ns);
    TG_CHECK(tg_engine_watching(&eng));
    TG_CHECK_EQ_U64(eng.st.late_ticks, 1);
    TG_CHECK(eng.st.max_delay_ns >= 3 * TICK_NS);
    /* 따라잡으려고 연달아 읽지 않고 지금부터 한 틱 뒤로 잡는다 */
    TG_CHECK_EQ_U64(tg_engine_deadline(&eng), now_ns + TICK_NS);
    env_down();
    TG_CHECK(strstr(logbuf, "loop late") != NULL);
}

static void test_sample_error(void)
{
    env_up_with(true);
    trigger();
    fp_write(psi_path, "garbage\n");
    tg_engine_tick(&eng, now_ns);
    now_ns += TICK_NS;
    tg_engine_tick(&eng, now_ns);
    TG_CHECK_EQ_U64(eng.st.sample_errors, 2);
    TG_CHECK(tg_engine_watching(&eng)); /* 일시적 읽기 실패로 관찰을 끊지 않는다 */
    env_down();
    TG_CHECK(strstr(logbuf, "sample read failed") != NULL);
}

/* ---------- 이벤트 루프 ---------- */

static void *send_term(void *arg)
{
    (void)arg;
    usleep(300 * 1000);
    kill(getpid(), SIGTERM);
    return NULL;
}

static void test_loop_signal_stops(void)
{
    struct tg_loop_fds f;
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    env_up_with(true);
    TG_CHECK(efd >= 0);
    f.sig_fd = sig_fd;
    f.trigger_fd = efd;
    f.trigger_events = POLLIN;
    kill(getpid(), SIGTERM); /* 막아 둔 신호는 signalfd로 들어온다 */
    TG_CHECK(tg_loop_run(&eng, &f) == 0);
    TG_CHECK_EQ_U64(eng.st.triggers, 0);
    close(efd);
    env_down();
}

static void test_loop_trigger_then_stop(void)
{
    struct tg_loop_fds f;
    pthread_t th;
    uint64_t one = 1;
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    env_up_with(true);
    TG_CHECK(efd >= 0);
    f.sig_fd = sig_fd;
    f.trigger_fd = efd;
    f.trigger_events = POLLIN;
    TG_CHECK(write(efd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    TG_CHECK(pthread_create(&th, NULL, send_term, NULL) == 0);
    TG_CHECK(tg_loop_run(&eng, &f) == 0);
    pthread_join(th, NULL);
    TG_CHECK_EQ_U64(eng.st.triggers, 1);
    TG_CHECK(eng.st.ticks >= 1); /* 트리거 뒤 첫 틱을 바로 처리하고 이후 틱도 이어진다 */
    close(efd);
    env_down();
}

static void test_trigger_open_failure(void)
{
    /* 범위 밖 값은 커널이 거부한다(또는 권한이 없다). 어느 쪽이든 음수 errno여야 한다 */
    int fd = tg_psi_trigger_open(5000000, 1000000);

    TG_CHECK(fd < 0);
    if (fd >= 0)
        close(fd);
}

int main(void)
{
    /* 어떤 스레드(로그, 스캔)보다 먼저 신호를 막는다. 데몬 시작 순서와 같다 */
    sig_fd = tg_signals_block();
    TG_CHECK(sig_fd >= 0);

    snprintf(root, sizeof(root), "/tmp/tg_engine_XXXXXX");
    if (mkdtemp(root) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(psi_path, sizeof(psi_path), "%s/psi", root);
    snprintf(io_path, sizeof(io_path), "%s/io", root);
    snprintf(mem_path, sizeof(mem_path), "%s/meminfo", root);
    snprintf(cg_dir, sizeof(cg_dir), "%s/cg", root);
    snprintf(fake_proc, sizeof(fake_proc), "%s/proc", root);

    TG_RUN(test_sample_collect);
    TG_RUN(test_io_path_decides);
    TG_RUN(test_io_path_absent);
    TG_RUN(test_io_file_missing_disables_io_path);
    TG_RUN(test_io_high_with_plenty_of_memory);
    TG_RUN(test_trigger_schedule);
    TG_RUN(test_calm);
    TG_RUN(test_dry_run_kill);
    TG_RUN(test_kill_then_calm);
    TG_RUN(test_kill_continues_while_thrashing);
    TG_RUN(test_relief_restores_cooldown);
    TG_RUN(test_hourly_limit_while_thrashing);
    TG_RUN(test_kill_failure_keeps_policy);
    TG_RUN(test_gone_at_kill);
    TG_RUN(test_read_failure_keeps_culprit);
    TG_RUN(test_long_read_failure_moves_on);
    TG_RUN(test_gone_candidate_is_dropped);
    TG_RUN(test_scan_open_failure_holds_then_moves_on);
    TG_RUN(test_mem_available_guard);
    TG_RUN(test_growth_is_chosen);
    TG_RUN(test_targets_full_is_reported);
    TG_RUN(test_size_threshold_follows_mem_total);
    TG_RUN(test_protected_culprit);
    TG_RUN(test_protection_is_rechecked);
    TG_RUN(test_oom_group);
    TG_RUN(test_holds_for_grace_candidate);
    TG_RUN(test_kill_waits_for_this_watch_scan);
    TG_RUN(test_late_tick);
    TG_RUN(test_sample_error);
    TG_RUN(test_loop_signal_stops);
    TG_RUN(test_loop_trigger_then_stop);
    TG_RUN(test_trigger_open_failure);

    {
        char cmd[128];

        snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
        if (system(cmd) != 0)
            fprintf(stderr, "임시 디렉터리 정리 실패: %s\n", root);
    }
    return tg_test_finish();
}
