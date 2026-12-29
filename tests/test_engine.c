/*
 * test_engine.c - 샘플 수집, 엔진, 이벤트 루프 단위 테스트
 *
 * 가짜 /proc 파일(PSI, meminfo)과 가짜 cgroup 디렉터리를 임시 폴더에 만들고, 틱 시각을
 * 직접 넘겨서 실제 시계 없이 동작을 확인한다. 설정은 윈도 1초(4칸), 틱 250 ms로 줄여 쓴다.
 * 실제로 프로세스가 죽는지는 VM 실험에서 확인한다(여기서는 cgroup.kill에 1이 쓰이는지만 본다).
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
#include "fault.h"
#include "loop.h"
#include "mono.h"
#include "protect.h"
#include "tg_test.h"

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
static enum tg_kill_scope scope_cfg = TG_SCOPE_PROCESS; /* 설정의 kill_scope */
static char mem_path[128];
static char parent[128];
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

static void write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);

    TG_CHECK(fd >= 0);
    if (fd >= 0) {
        TG_CHECK(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
        close(fd);
    }
}

static void set_full(uint64_t total_us)
{
    char s[256];

    snprintf(s, sizeof(s),
             "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
             "full avg10=0.00 avg60=0.00 avg300=0.00 total=%llu\n",
             (unsigned long long)total_us);
    write_file(psi_path, s);
}

static void set_io(uint64_t total_us)
{
    char s[256];

    snprintf(s, sizeof(s),
             "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
             "full avg10=0.00 avg60=0.00 avg300=0.00 total=%llu\n",
             (unsigned long long)total_us);
    write_file(io_path, s);
}

static void set_avail_kib(uint64_t kib)
{
    char s[256];

    snprintf(s, sizeof(s),
             "MemTotal:        1048576 kB\nMemFree:          100000 kB\n"
             "MemAvailable:    %llu kB\n",
             (unsigned long long)kib);
    write_file(mem_path, s);
}

static void cg_path(char *out, size_t cap, const char *name, const char *file)
{
    snprintf(out, cap, "%s/%s/%s", parent, name, file);
}

static void mk_cg(const char *name, uint64_t bytes)
{
    char p[256];
    char v[32];

    snprintf(p, sizeof(p), "%s/%s", parent, name);
    TG_CHECK(mkdir(p, 0700) == 0);
    cg_path(p, sizeof(p), name, "cgroup.kill");
    write_file(p, "");
    cg_path(p, sizeof(p), name, "cgroup.procs"); /* 프로세스가 없다. 없으면 보호 여부를 알 수 없어 통째로 종료하지 않는다 */
    write_file(p, "");
    cg_path(p, sizeof(p), name, "memory.current");
    snprintf(v, sizeof(v), "%llu\n", (unsigned long long)bytes);
    write_file(p, v);
}

static void set_current(const char *name, uint64_t bytes)
{
    char p[256];
    char v[32];

    cg_path(p, sizeof(p), name, "memory.current");
    snprintf(v, sizeof(v), "%llu\n", (unsigned long long)bytes);
    write_file(p, v);
}

static void read_kill(const char *name, char *out, size_t cap)
{
    char p[256];
    int fd;
    ssize_t n;

    cg_path(p, sizeof(p), name, "cgroup.kill");
    fd = open(p, O_RDONLY);
    TG_CHECK(fd >= 0);
    n = fd >= 0 ? read(fd, out, cap - 1) : 0;
    out[n < 0 ? 0 : n] = '\0';
    if (fd >= 0)
        close(fd);
}

/* ---------- 시험 환경 ---------- */

static struct tg_config cfg;
static struct tg_log lg;
static struct tg_scanner sc;
static struct tg_engine eng;
static uint64_t now_ns;
static uint64_t full_us;
static bool env_up;

/* A는 400 MiB, B는 50 MiB, 여유 메모리는 4.9%. 시스템 압력 누적은 0에서 시작한다. */
static void env_up_with(bool dry_run)
{
    struct tg_log_opts o;
    char cmd[256];

    snprintf(cmd, sizeof(cmd), "rm -rf %s/cg && mkdir %s/cg", root, root);
    TG_CHECK(system(cmd) == 0);
    mk_cg("A", MIB(400));
    mk_cg("B", MIB(50));
    full_us = 0;
    set_full(full_us);
    io_us = 0;
    if (io_file_exists)
        set_io(io_us);
    set_avail_kib(50 * 1024);

    tg_config_defaults(&cfg);
    snprintf(cfg.target_parent, sizeof(cfg.target_parent), "%s", parent);
    cfg.sustain_sec = 1;
    cfg.sample_interval_ms = 250;
    cfg.dry_run = dry_run;
    cfg.io_full_pct = io_cfg_pct;
    cfg.kill_scope = scope_cfg;
    cfg.startup_grace_sec = 0; /* 유예는 test_judge에서 가짜 시각으로 확인한다 */

    loglen = 0;
    logbuf[0] = '\0';
    memset(&o, 0, sizeof(o));
    o.nslots = 64;
    o.sink = test_sink;
    TG_CHECK(tg_log_open(&lg, &o) == 0);
    TG_CHECK(tg_scanner_start(&sc, parent, NULL, 0, 60000) == 0);
    TG_CHECK(tg_engine_init(&eng, &cfg, &lg, &sc, psi_path, use_io ? io_path : NULL, mem_path) == 0);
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
    TG_CHECK(strstr(logbuf, "judge kill cand=A dry_run=1") != NULL);
    TG_CHECK(strstr(logbuf, "path=io") != NULL);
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
    set_current("B", 0);
    {
        char p[256];

        cg_path(p, sizeof(p), "B", "memory.current");
        write_file(p, "max\n");
    }
    t = tg_scanner_acquire(&sc);
    TG_CHECK(tg_sample_collect(&r, t, 6, &sb) == 0);
    TG_CHECK_EQ_U64(sb.s.ncand, 2);
    TG_CHECK_EQ_U64(sb.read_failed, 1);
    for (uint32_t i = 0; i < sb.s.ncand; i++)
        TG_CHECK(sb.cand[i].unread == (strcmp(sb.cand[i].name, "B") == 0));
    tg_scanner_release(&sc);

    /* 시스템 값이 이상하면 실패한다 */
    write_file(mem_path, "MemTotal: 1048576 kB\n");
    t = tg_scanner_acquire(&sc);
    TG_CHECK(tg_sample_collect(&r, t, 7, &sb) == -EINVAL);
    tg_scanner_release(&sc);
    write_file(psi_path, "garbage\n");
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
    char buf[8];

    env_up_with(true);
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK(!tg_engine_watching(&eng));
    TG_CHECK_EQ_U64(eng.st.dry_kills, 1);
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    read_kill("A", buf, sizeof(buf));
    TG_CHECK(strcmp(buf, "") == 0); /* dry-run은 쓰지 않는다 */

    /* 가상 종료도 쿨다운을 소모한다: 다음 관찰은 쿨다운으로 건너뛴다 */
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 1);
    TG_CHECK_EQ_U64(eng.st.skips, 1);
    TG_CHECK(tg_engine_watching(&eng)); /* 쿨다운이 끝나기를 기다리며 계속 관찰 */
    env_down();

    TG_CHECK(strstr(logbuf, "judge kill cand=A dry_run=1 result=0") != NULL);
    TG_CHECK(strstr(logbuf, "growing=0") != NULL);
    TG_CHECK(strstr(logbuf, "judge cand name=A") != NULL);
    TG_CHECK(strstr(logbuf, "judge cand name=B") != NULL);
    TG_CHECK(strstr(logbuf, "judge skip reason=cooldown") != NULL);
}

static void test_real_kill(void)
{
    char a[8];
    char b[8];

    env_up_with(false);
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 0);
    read_kill("A", a, sizeof(a));
    read_kill("B", b, sizeof(b));
    TG_CHECK(strcmp(a, "1") == 0);
    TG_CHECK(strcmp(b, "") == 0); /* 다른 후보는 건드리지 않는다 */
    env_down();
    TG_CHECK(strstr(logbuf, "judge kill cand=A dry_run=0 result=0") != NULL);
}

static void test_kill_failure_keeps_policy(void)
{
    char p[256];
    char a[8];

    env_up_with(false);
    cg_path(p, sizeof(p), "A", "cgroup.kill");
    TG_CHECK(unlink(p) == 0); /* 이 커널에는 cgroup.kill이 없는 상황 */

    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kill_errors, 1);
    TG_CHECK_EQ_U64(eng.st.kills, 0);

    /* 실패는 쿨다운을 소모하지 않으므로 파일이 생기면 다음 관찰에서 바로 종료한다 */
    write_file(p, "");
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    read_kill("A", a, sizeof(a));
    TG_CHECK(strcmp(a, "1") == 0);
    env_down();
    TG_CHECK(strstr(logbuf, "judge kill cand=A dry_run=0 result=-95") != NULL); /* -ENOTSUP */
}

/* 후보 name의 memory.current 읽기를 err로 실패시킨다. err가 0이면 다시 성공하게 한다 */
static void fail_reads(const char *name, int err)
{
    const struct tg_target *t = tg_targets_find(tg_scanner_acquire(&sc), name);

    TG_CHECK(t != NULL);
    if (err != 0 && t != NULL)
        fault_on(FAULT_PREAD, t->current_fd, NULL, err);
    else
        fault_off();
    tg_scanner_release(&sc);
}

static void check_killed(bool a_killed, bool b_killed)
{
    char a[8];
    char b[8];

    read_kill("A", a, sizeof(a));
    read_kill("B", b, sizeof(b));
    TG_CHECK(strcmp(a, a_killed ? "1" : "") == 0);
    TG_CHECK(strcmp(b, b_killed ? "1" : "") == 0);
}

/* 원인 A(400 MiB)를 한 틱 못 읽어도 무고한 B(300 MiB)를 대신 종료하지 않는다. 종료가 늦어지지도 않는다 */
static void test_read_failure_keeps_culprit(void)
{
    for (int at = 0; at < 5; at++) {
        env_up_with(false);
        set_current("B", MIB(300));
        trigger();
        for (int i = 0; i < 5; i++) {
            fail_reads("A", i == at ? ENOMEM : 0);
            ticks(1, FULL60_US);
        }
        fail_reads("A", 0);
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
    set_current("B", MIB(300));
    set_avail_kib(600 * 1024); /* 기록이 낡을 때까지는 종료하지 않게 한다 */
    trigger();
    ticks(5, FULL60_US);
    fail_reads("A", EIO);
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    set_avail_kib(50 * 1024);
    ticks(1, FULL60_US);
    fail_reads("A", 0);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    check_killed(false, true);
    env_down();
}

/* cgroup이 사라진 것(ENODEV)이면 옛 기록으로 붙잡지 않고 바로 뺀다 */
static void test_gone_candidate_is_dropped(void)
{
    env_up_with(false);
    set_current("B", MIB(300));
    trigger();
    ticks(3, FULL60_US);
    fail_reads("A", ENODEV);
    ticks(2, FULL60_US);
    fail_reads("A", 0);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    TG_CHECK_EQ_U64(eng.st.cand_read_errors, 0);
    check_killed(false, true);
    env_down();
}

/*
 * 종료를 결정한 순간 원인 A의 cgroup이 사라졌다(열어 둔 fd로는 아직 읽힌다). 메모리가 이미 풀렸을 수
 * 있으므로 B를 대신 종료하지 않고, 정책에도 세지 않는다. 다음 관찰에서도 스래싱이면 B를 종료한다.
 */
static void test_cgroup_gone_at_kill(void)
{
    char cmd[256];
    char b[8];

    env_up_with(false);
    set_current("B", MIB(300));
    trigger();
    ticks(4, FULL60_US);
    snprintf(cmd, sizeof(cmd), "rm -r %s/A", parent);
    TG_CHECK(system(cmd) == 0);
    ticks(1, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kill_errors, 1);
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    TG_CHECK_EQ_U64(eng.policy.count, 0);
    TG_CHECK(!tg_engine_watching(&eng));
    read_kill("B", b, sizeof(b));
    TG_CHECK(strcmp(b, "") == 0);

    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    read_kill("B", b, sizeof(b));
    TG_CHECK(strcmp(b, "1") == 0);
    env_down();
    TG_CHECK(strstr(logbuf, "judge kill cand=A dry_run=0 result=-2") != NULL); /* -ENOENT */
}

/*
 * 스캔이 원인 A를 열지 못했다. A가 표에 없다고 해서 바로 B를 종료하지 않는다. 다만 윈도 길이만큼
 * 기다려도 열리지 않으면 표에 있는 후보로 판단한다(종료가 끝없이 밀리지 않게).
 */
static void test_scan_open_failure_holds_then_moves_on(void)
{
    uint64_t since;

    env_up_with(false);
    set_current("B", MIB(300));
    fault_on(FAULT_OPENAT, -1, "A/memory.current", ENOMEM);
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
    check_killed(false, false);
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
        set_current("B", MIB(50) + MIB(40) * (uint64_t)i);
        ticks(1, FULL60_US);
    }
    TG_CHECK_EQ_U64(eng.st.dry_kills, 1);
    env_down();
    TG_CHECK(strstr(logbuf, "judge kill cand=B") != NULL);
    TG_CHECK(strstr(logbuf, "growing=1") != NULL);
}

static void test_targets_full_is_reported(void)
{
    char name[16];

    env_up_with(true);
    tg_scanner_stop(&sc); /* 표를 다시 만들 수 있도록 멈춘 뒤 후보를 더한다 */
    for (int i = 0; i < 34; i++) {
        snprintf(name, sizeof(name), "X%02d", i);
        mk_cg(name, MIB(1));
    }
    TG_CHECK(tg_scanner_start(&sc, parent, NULL, 0, 60000) == 0);
    trigger();
    ticks(2, 0);
    ticks(1, 0); /* 같은 관찰에서는 한 번만 알린다 */
    env_down();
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
    TG_CHECK(tg_scanner_start(&sc, parent, NULL, UINT64_MAX, 10) == 0);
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

static void test_unknown_protection_excludes_candidate(void)
{
    char p[256];

    env_up_with(false);
    /* A는 가장 크지만 cgroup.procs를 담을 때도 종료 직전에도 읽을 수 없다. 믿을 결과가 없으면 종료하지 않는다 */
    cg_path(p, sizeof(p), "A", "cgroup.procs");
    TG_CHECK(unlink(p) == 0);
    set_current("B", MIB(300));

    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    {
        char a[8];
        char b[8];

        read_kill("A", a, sizeof(a));
        read_kill("B", b, sizeof(b));
        TG_CHECK(strcmp(a, "") == 0); /* A는 건드리지 않는다 */
        TG_CHECK(strcmp(b, "1") == 0);
    }
    env_down();
    TG_CHECK(strstr(logbuf, "judge kill cand=B") != NULL);
    TG_CHECK(strstr(logbuf, "protected=1") != NULL);
}

/*
 * 담을 때는 보호가 아니었는데 종료 직전에는 확인하지 못한다. 담을 때의 결과를 믿고 종료한다.
 * 건너뛰면 매번 확인에 실패하는 서버에서 영영 종료하지 못한다.
 */
static void test_recheck_failure_trusts_admission(void)
{
    for (int timeout = 0; timeout < 2; timeout++) {
        char p[256];
        char a[8];

        env_up_with(false);
        trigger();
        if (timeout) {
            cg_path(p, sizeof(p), "A", "cgroup.procs");
            write_file(p, "1\n"); /* 프로세스를 보기 전에 예산이 끝난다 */
            eng.pick_budget_ns = 0;
        } else {
            cg_path(p, sizeof(p), "A", "cgroup.procs");
            TG_CHECK(unlink(p) == 0);
        }
        ticks(5, FULL60_US);
        TG_CHECK_EQ_U64(eng.st.kills, 1);
        read_kill("A", a, sizeof(a));
        TG_CHECK(strcmp(a, "1") == 0);
        env_down();
    }
}

static void test_kill_waits_for_this_watch_scan(void)
{
    char moved[256];

    env_up_with(false);
    trigger();
    ticks(5, 0); /* 첫 관찰은 진정으로 끝난다. 표는 남는다 */
    TG_CHECK(!tg_engine_watching(&eng));
    /* 지난 관찰의 표가 있어도, 이번 관찰의 스캔이 끝나지 못하면 종료하지 않는다(폴더를 옮겨 실패시킨다) */
    snprintf(moved, sizeof(moved), "%s/cg-moved", root);
    TG_CHECK(rename(parent, moved) == 0);
    tg_engine_trigger(&eng, now_ns);
    ticks(6, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    TG_CHECK_EQ_U64(eng.st.skips, 1);
    TG_CHECK(tg_engine_watching(&eng)); /* 포기하지 않고 계속 지켜본다 */

    /* 스캔이 끝나면 샘플을 다시 모으지 않고 바로 종료한다 */
    TG_CHECK(rename(moved, parent) == 0);
    tg_scanner_watch(&sc, true); /* 시험의 스캔 간격이 길어 재시도를 앞당긴다 */
    TG_CHECK(wait_checked());
    ticks(1, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    env_down();
    TG_CHECK(strstr(logbuf, "judge skip reason=targets_stale") != NULL);
    TG_CHECK(strstr(logbuf, "judge kill cand=A") != NULL);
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
    write_file(psi_path, "garbage\n");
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

/* ---------- 프로세스 단위 종료 ----------
 *
 * pidfd는 실제 프로세스에만 열리므로 잠든 자식을 띄우고, 그 PID 이름으로 가짜 /proc(<root>/proc)을 만든다.
 * 가짜 cgroup 루트는 <root>라서 후보 A의 경로는 "/cg/A"다. 보호 확인(스캔 스레드)은 실제 /proc을 읽으므로
 * 자식의 실제 oom_score_adj(0)를 보고 보호되지 않은 것으로 본다.
 */

static char fake_proc[128];

/* 아직 거두지 않은 자식. fork가 실패하면 이것들을 정리하고 끝낸다 */
#define MAX_SPAWNED 8
static pid_t spawned[MAX_SPAWNED];

static void forget(pid_t p)
{
    for (int i = 0; i < MAX_SPAWNED; i++)
        if (spawned[i] == p)
            spawned[i] = 0;
}

static void reap(pid_t p)
{
    if (p <= 0)
        return;
    kill(p, SIGKILL);
    waitpid(p, NULL, 0);
    forget(p);
}

static pid_t spawn_sleeper(void)
{
    pid_t p = fork();
    int slot = -1;

    if (p == 0) {
        pause();
        _exit(0);
    }
    for (int i = 0; i < MAX_SPAWNED && p > 0; i++) {
        if (spawned[i] == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        /* -1을 넘기면 reap의 kill(-1)이 다른 프로세스까지 죽인다. 이미 띄운 자식을 거두고 끝낸다 */
        perror("spawn_sleeper");
        reap(p);
        for (int i = 0; i < MAX_SPAWNED; i++)
            reap(spawned[i]);
        exit(1);
    }
    spawned[slot] = p;
    return p;
}

/* 자식이 끝나기를 최대 5초 기다린다. 끝나지 않으면 직접 죽여 거두고 false(테스트가 멈추지 않게 한다) */
static bool wait_exit(pid_t p, int *status)
{
    for (int i = 0; i < 500; i++) {
        pid_t w = waitpid(p, status, WNOHANG);

        if (w == p)
            return true;
        if (w < 0)
            return false;
        usleep(10000);
    }
    kill(p, SIGKILL);
    waitpid(p, status, 0);
    return false;
}

/* 가짜 프로세스 하나: 소속 cgroup, 부모, RssAnon(KiB). oom_score_adj는 0 */
static void mk_fake_proc(long pid, const char *cg, long ppid, long anon_kib)
{
    char p[256];
    char v[256];

    snprintf(p, sizeof(p), "%s/%ld", fake_proc, pid);
    mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/%ld/cgroup", fake_proc, pid);
    snprintf(v, sizeof(v), "0::%s\n", cg);
    write_file(p, v);
    snprintf(p, sizeof(p), "%s/%ld/oom_score_adj", fake_proc, pid);
    write_file(p, "0\n");
    snprintf(p, sizeof(p), "%s/%ld/status", fake_proc, pid);
    snprintf(v, sizeof(v), "Name:\tw\nPPid:\t%ld\nRssAnon:\t%ld kB\n", ppid, anon_kib);
    write_file(p, v);
}

/* A에 메인(작음)과 워커(big_kib)를 둔다. other_kib > 0이면 워커를 하나 더 둔다 */
static void setup_workers(pid_t main_pid, pid_t big, long big_kib, pid_t other, long other_kib)
{
    char p[256];
    char v[96];
    char cmd[300];

    snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir %s", fake_proc, fake_proc);
    TG_CHECK(system(cmd) == 0);
    mk_fake_proc(1, "/init.scope", 0, 1000);
    mk_fake_proc(main_pid, "/cg/A", 1, 10000);
    mk_fake_proc(big, "/cg/A", main_pid, big_kib);
    if (other_kib > 0) {
        mk_fake_proc(other, "/cg/A", main_pid, other_kib);
        snprintf(v, sizeof(v), "%ld\n%ld\n%ld\n", (long)main_pid, (long)big, (long)other);
    } else {
        snprintf(v, sizeof(v), "%ld\n%ld\n", (long)main_pid, (long)big);
    }
    cg_path(p, sizeof(p), "A", "cgroup.procs");
    write_file(p, v);
    TG_CHECK(tg_engine_enable_process_kill(&eng, fake_proc, root) == 0);
    TG_CHECK(strcmp(eng.cg_parent, "/cg") == 0);
}

static bool alive(pid_t p)
{
    pid_t w = waitpid(p, NULL, WNOHANG);

    if (w == p)
        forget(p); /* 이미 거뒀다 */
    return w == 0;
}

/*
 * 확인 중인 cgroup과 이름은 같아도 다른 인스턴스(다시 만들어짐)이거나 처음 신원을 읽지 못했으면 확대하지 않는다.
 * 그 후보는 일반 후보처럼 처리된다(여기서는 남은 프로세스가 메인뿐이라 why=main으로 통째 종료).
 */
static void test_process_no_escalate_unknown_instance(void)
{
    for (int variant = 0; variant < 2; variant++) {
        pid_t main_pid = spawn_sleeper();
        pid_t big = spawn_sleeper();
        int status = 0;

        env_up_with(false);
        setup_workers(main_pid, big, 300000, 0, 0);
        trigger();
        ticks(5, FULL60_US);
        TG_CHECK_EQ_U64(eng.st.proc_kills, 1);
        TG_CHECK(wait_exit(big, &status));
        forget(big);
        TG_CHECK(eng.confirm.active);
        TG_CHECK(eng.confirm.have_id);
        if (variant == 0)
            eng.confirm.ino ^= 1; /* 같은 이름으로 다시 만들어진 cgroup을 흉내 낸다 */
        else
            eng.confirm.have_id = false; /* 처음 신원을 읽지 못한 경우 */

        ticks(5, FULL60_US);
        TG_CHECK_EQ_U64(eng.st.escalations, 0);
        env_down();
        TG_CHECK(strstr(logbuf, "why=escalate") == NULL);
        TG_CHECK(strstr(logbuf, "scope=cgroup why=main") != NULL);
        reap(main_pid);
    }
}

/*
 * 담을 때(실제 /proc 기준)는 보호가 아니라고 했지만, 하나를 고를 때 그 cgroup에서 보호 프로세스(-1000)를
 * 봤다면 확인 구간 뒤에도 통째로 확대하지 않는다. 확대 직전의 재확인이 시간 예산을 넘겨 끝나지 않아도,
 * 담을 때의 결과보다 최근에 본 것이 우선한다.
 */
static void test_process_no_escalate_after_protected_seen(void)
{
    for (int timeout = 0; timeout < 2; timeout++) {
        pid_t main_pid = spawn_sleeper();
        pid_t big = spawn_sleeper();
        const struct tg_target *tgt;
        char a[8];
        char p[256];
        int status = 0;

        env_up_with(false);
        setup_workers(main_pid, big, 300000, 0, 0);
        snprintf(p, sizeof(p), "%s/%ld/oom_score_adj", fake_proc, (long)main_pid);
        write_file(p, "-1000\n");
        trigger();
        ticks(5, FULL60_US);
        TG_CHECK_EQ_U64(eng.st.proc_kills, 1);
        TG_CHECK(wait_exit(big, &status));
        forget(big);
        TG_CHECK(eng.confirm.active);
        TG_CHECK(eng.confirm.saw_protected);
        tgt = tg_targets_find(tg_scanner_acquire(&sc), "A");
        TG_CHECK(tgt != NULL && tgt->protect == TG_PROTECT_NO);
        tg_scanner_release(&sc);
        if (timeout)
            eng.pick_budget_ns = 0; /* 재확인이 보호 프로세스를 보기 전에 예산이 끝난다 */

        ticks(5, FULL60_US);
        TG_CHECK_EQ_U64(eng.st.escalations, 0);
        read_kill("A", a, sizeof(a));
        TG_CHECK(strcmp(a, "") == 0); /* 보호 프로세스가 든 cgroup은 통째로 죽이지 않았다 */
        TG_CHECK(alive(main_pid));
        env_down();
        TG_CHECK(strstr(logbuf, "reason=single_only cand=A why=escalate") != NULL);
        reap(main_pid);
    }
}

/*
 * 1등 A는 보호 프로세스 때문에 처리할 수 없고 남은 B는 유예 중이다. 관찰을 끝내지 않고 기다렸다가
 * B의 유예가 끝나면 종료한다.
 */
static void test_process_holds_for_grace_candidate(void)
{
    pid_t main_pid = spawn_sleeper();
    pid_t big = spawn_sleeper();
    char k[8];
    char p[256];
    char *first;
    struct tg_targets *cur;

    env_up_with(false);
    set_current("B", MIB(200));
    setup_workers(main_pid, big, 300000, 0, 0);
    snprintf(p, sizeof(p), "%s/%ld/oom_score_adj", fake_proc, (long)main_pid);
    write_file(p, "-1000\n");
    snprintf(p, sizeof(p), "%s/%ld/oom_score_adj", fake_proc, (long)big);
    write_file(p, "-1000\n");
    eng.judge.grace_sec = 30;
    trigger();
    cur = &sc.tbl[atomic_load(&sc.current)];
    for (uint32_t i = 0; i < cur->n; i++) {
        if (strcmp(cur->t[i].name, "A") == 0)
            cur->t[i].first_seen_ns = 0; /* A만 유예가 없다. 스캔 간격이 1분이라 스캔 스레드는 쉬고 있다 */
    }
    ticks(12, FULL60_US);
    TG_CHECK(tg_engine_watching(&eng));
    TG_CHECK_EQ_U64(eng.st.kills, 0);

    eng.judge.grace_sec = 0; /* B의 유예가 끝났다 */
    ticks(1, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    read_kill("B", k, sizeof(k));
    TG_CHECK(strcmp(k, "1") == 0);
    env_down();
    first = strstr(logbuf, "reason=single_only cand=A");
    TG_CHECK(first != NULL && strstr(first + 1, "reason=single_only cand=A") == NULL);
    first = strstr(logbuf, "judge skip reason=grace");
    TG_CHECK(first != NULL && strstr(first + 1, "judge skip reason=grace") == NULL);
    reap(main_pid);
    reap(big);
}

/* 워커 하나만 죽이고, 그래도 스래싱이면 같은 cgroup을 쿨다운 없이 통째로 확대한다. 정책에는 1회만 센다 */
static void test_process_kill_then_escalate(void)
{
    pid_t main_pid = spawn_sleeper();
    pid_t big = spawn_sleeper();
    char a[8];
    char want[64];
    int status = 0;

    env_up_with(false);
    setup_workers(main_pid, big, 300000, 0, 0);
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    TG_CHECK_EQ_U64(eng.st.proc_kills, 1);
    TG_CHECK(wait_exit(big, &status));
    forget(big);
    TG_CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    TG_CHECK(alive(main_pid));
    read_kill("A", a, sizeof(a));
    TG_CHECK(strcmp(a, "") == 0); /* cgroup은 건드리지 않았다 */
    TG_CHECK(eng.confirm.active);
    TG_CHECK(tg_engine_watching(&eng)); /* 확인 구간: 새 윈도로 계속 본다 */
    TG_CHECK_EQ_U64(eng.policy.count, 0);

    /* 그래도 압력이 그대로다: 새 윈도가 차면 통째로 확대한다 */
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.escalations, 1);
    TG_CHECK_EQ_U64(eng.st.kills, 2);
    read_kill("A", a, sizeof(a));
    TG_CHECK(strcmp(a, "1") == 0);
    TG_CHECK(!eng.confirm.active);
    TG_CHECK(!tg_engine_watching(&eng));
    TG_CHECK_EQ_U64(eng.policy.count, 1); /* 같은 사건이라 1회 */
    env_down();

    snprintf(want, sizeof(want), "scope=process pid=%ld anon_kib=300000", (long)big);
    TG_CHECK(strstr(logbuf, want) != NULL);
    TG_CHECK(strstr(logbuf, "share_x100=9677 nproc=2 pick_us=") != NULL);
    TG_CHECK(strstr(logbuf, "judge kill cand=A dry_run=0 result=0 scope=cgroup why=escalate") != NULL);
    TG_CHECK(strstr(logbuf, "judge confirm cand=A outcome=escalate") != NULL);
    reap(main_pid);
}

/*
 * 원인 프로세스를 고른 뒤 신호를 보내기 전에 그 프로세스가 스스로 끝났다. 메모리가 이미 풀렸을 수 있으므로
 * 바로 통째로 종료하지 않고 확인 구간에서 지켜본다. 압력이 풀리면 아무것도 종료하지 않는다.
 */
static void test_process_gone_at_kill(void)
{
    pid_t main_pid = spawn_sleeper();
    pid_t big = spawn_sleeper();
    char a[8];

    env_up_with(false);
    setup_workers(main_pid, big, 300000, 0, 0);
    trigger();
    fault_on(FAULT_SIGNAL, -1, NULL, ESRCH);
    ticks(5, FULL60_US);
    fault_off();
    TG_CHECK(eng.confirm.active);
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    TG_CHECK_EQ_U64(eng.st.kill_errors, 0);
    read_kill("A", a, sizeof(a));
    TG_CHECK(strcmp(a, "") == 0);

    ticks(5, 0);
    TG_CHECK(!eng.confirm.active);
    TG_CHECK(!tg_engine_watching(&eng));
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    read_kill("A", a, sizeof(a));
    TG_CHECK(strcmp(a, "") == 0);
    TG_CHECK(alive(main_pid));
    env_down();
    TG_CHECK(strstr(logbuf, "judge kill cand=A dry_run=0 result=-3 scope=process") != NULL); /* -ESRCH */
    TG_CHECK(strstr(logbuf, "judge confirm cand=A outcome=calm") != NULL);
    reap(big);
    reap(main_pid);
}

/* 하나만 죽여서 풀리면 확인 구간이 진정으로 끝나고, 종료 시각으로 1회 기록한다 */
static void test_process_kill_then_calm(void)
{
    pid_t main_pid = spawn_sleeper();
    pid_t big = spawn_sleeper();
    uint64_t kill_at;

    env_up_with(false);
    setup_workers(main_pid, big, 300000, 0, 0);
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.proc_kills, 1);
    kill_at = eng.confirm.kill_ns;
    ticks(8, 0);
    TG_CHECK(!eng.confirm.active);
    TG_CHECK(!tg_engine_watching(&eng));
    TG_CHECK_EQ_U64(eng.policy.count, 1);
    TG_CHECK_EQ_U64(eng.policy.kill_ns[0], kill_at);
    TG_CHECK_EQ_U64(eng.st.escalations, 0);
    env_down();
    TG_CHECK(strstr(logbuf, "judge confirm cand=A outcome=calm") != NULL);
    reap(big);
    reap(main_pid);
}

/* 1등이 절반 미만이면 지금처럼 통째로 종료하고 이유를 남긴다 */
static void test_process_not_dominant_kills_whole(void)
{
    pid_t main_pid = spawn_sleeper();
    pid_t w1 = spawn_sleeper();
    pid_t w2 = spawn_sleeper();
    char a[8];

    env_up_with(false);
    setup_workers(main_pid, w1, 200000, w2, 200000);
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.kills, 1);
    TG_CHECK_EQ_U64(eng.st.proc_kills, 0);
    read_kill("A", a, sizeof(a));
    TG_CHECK(strcmp(a, "1") == 0);
    TG_CHECK(alive(w1) && alive(w2));
    TG_CHECK(!eng.confirm.active);
    TG_CHECK_EQ_U64(eng.policy.count, 1);
    env_down();
    TG_CHECK(strstr(logbuf, "scope=cgroup why=not_dominant") != NULL);
    reap(w1);
    reap(w2);
    reap(main_pid);
}

/* dry-run도 실제 모드와 같은 흐름을 기록한다(하나 → 확인 → 통째 확대). 아무도 죽이지 않는다 */
static void test_process_dry_run(void)
{
    pid_t main_pid = spawn_sleeper();
    pid_t big = spawn_sleeper();

    env_up_with(true);
    setup_workers(main_pid, big, 300000, 0, 0);
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 1);
    TG_CHECK_EQ_U64(eng.st.proc_kills, 1);
    TG_CHECK(alive(big));
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 2);
    TG_CHECK_EQ_U64(eng.st.escalations, 1);
    TG_CHECK_EQ_U64(eng.st.kills, 0);
    TG_CHECK_EQ_U64(eng.policy.count, 1);
    TG_CHECK(alive(big) && alive(main_pid));
    env_down();
    TG_CHECK(strstr(logbuf, "judge kill cand=A dry_run=1 result=0 scope=process") != NULL);
    TG_CHECK(strstr(logbuf, "judge kill cand=A dry_run=1 result=0 scope=cgroup why=escalate") != NULL);
    reap(big);
    reap(main_pid);
}

/* kill_scope=cgroup이면 프로세스를 읽지 않고 지금처럼 통째로 종료한다 */
static void test_scope_cgroup(void)
{
    pid_t main_pid = spawn_sleeper();
    pid_t big = spawn_sleeper();

    scope_cfg = TG_SCOPE_CGROUP;
    env_up_with(true);
    setup_workers(main_pid, big, 300000, 0, 0);
    trigger();
    ticks(5, FULL60_US);
    TG_CHECK_EQ_U64(eng.st.dry_kills, 1);
    TG_CHECK_EQ_U64(eng.st.proc_kills, 0);
    TG_CHECK(!eng.confirm.active);
    TG_CHECK(!tg_engine_watching(&eng));
    TG_CHECK(tg_engine_enable_process_kill(&eng, fake_proc, "/elsewhere") == -EXDEV);
    env_down();
    scope_cfg = TG_SCOPE_PROCESS;
    TG_CHECK(strstr(logbuf, "scope=cgroup why=scope_cgroup") != NULL);
    reap(big);
    reap(main_pid);
}

/* 표에서 name의, 담을 때 확인한 보호 상태를 바꾼다. 스캔 간격이 1분이라 스캔 스레드는 쉬고 있다 */
static void set_admitted(const char *name, uint8_t state)
{
    struct tg_targets *t = &sc.tbl[atomic_load(&sc.current)];

    for (uint32_t i = 0; i < t->n; i++) {
        if (strcmp(t->t[i].name, name) == 0)
            t->t[i].protect = state;
    }
}

/*
 * 프로세스를 훑지 않고 통째로 종료하는 두 경로(kill_scope=cgroup, memory.oom.group=1)도 종료 직전에
 * 확인한다. 직전 결과가 담을 때의 결과보다 우선한다.
 */
static void test_whole_kill_is_rechecked(void)
{
    for (int variant = 0; variant < 4; variant++) {
        bool by_scope = variant < 2;
        bool now_protected = variant % 2 == 0;
        pid_t main_pid = spawn_sleeper();
        pid_t big = spawn_sleeper();
        char p[256];
        char a[8];

        scope_cfg = by_scope ? TG_SCOPE_CGROUP : TG_SCOPE_PROCESS;
        env_up_with(false);
        setup_workers(main_pid, big, 300000, 0, 0);
        if (!by_scope) {
            cg_path(p, sizeof(p), "A", "memory.oom.group");
            write_file(p, "1\n");
        }
        if (now_protected) {
            snprintf(p, sizeof(p), "%s/%ld/oom_score_adj", fake_proc, (long)main_pid);
            write_file(p, "-1000\n");
        }
        trigger();
        /* 담을 때의 결과는 직전 결과와 반대로 둔다 */
        set_admitted("A", now_protected ? TG_PROTECT_NO : TG_PROTECT_YES);
        ticks(5, FULL60_US);
        TG_CHECK_EQ_U64(eng.st.kills, now_protected ? 0 : 1);
        read_kill("A", a, sizeof(a));
        TG_CHECK(strcmp(a, now_protected ? "" : "1") == 0);
        env_down();
        TG_CHECK(strstr(logbuf, by_scope ? "why=scope_cgroup" : "why=oom_group") != NULL);
        TG_CHECK((strstr(logbuf, "reason=single_only cand=A") != NULL) == now_protected);
        reap(big);
        reap(main_pid);
    }
    scope_cfg = TG_SCOPE_PROCESS;
}

/* 원인 프로세스를 고르다 시간을 넘기면 담을 때의 결과로 통째 종료를 정한다 */
static void test_pick_timeout_uses_admission(void)
{
    for (int prot = 0; prot < 2; prot++) {
        pid_t main_pid = spawn_sleeper();
        pid_t big = spawn_sleeper();
        char a[8];

        env_up_with(false);
        setup_workers(main_pid, big, 300000, 0, 0);
        eng.pick_budget_ns = 0;
        trigger();
        set_admitted("A", prot ? TG_PROTECT_YES : TG_PROTECT_NO);
        ticks(5, FULL60_US);
        read_kill("A", a, sizeof(a));
        TG_CHECK(strcmp(a, prot ? "" : "1") == 0);
        env_down();
        TG_CHECK(strstr(logbuf, "why=timeout") != NULL);
        reap(big);
        reap(main_pid);
    }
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
    snprintf(parent, sizeof(parent), "%s/cg", root);
    snprintf(fake_proc, sizeof(fake_proc), "%s/proc", root);

    TG_RUN(test_sample_collect);
    TG_RUN(test_io_path_decides);
    TG_RUN(test_io_path_absent);
    TG_RUN(test_io_file_missing_disables_io_path);
    TG_RUN(test_io_high_with_plenty_of_memory);
    TG_RUN(test_trigger_schedule);
    TG_RUN(test_calm);
    TG_RUN(test_dry_run_kill);
    TG_RUN(test_real_kill);
    TG_RUN(test_kill_failure_keeps_policy);
    TG_RUN(test_read_failure_keeps_culprit);
    TG_RUN(test_long_read_failure_moves_on);
    TG_RUN(test_gone_candidate_is_dropped);
    TG_RUN(test_cgroup_gone_at_kill);
    TG_RUN(test_scan_open_failure_holds_then_moves_on);
    TG_RUN(test_mem_available_guard);
    TG_RUN(test_growth_is_chosen);
    TG_RUN(test_targets_full_is_reported);
    TG_RUN(test_size_threshold_follows_mem_total);
    TG_RUN(test_unknown_protection_excludes_candidate);
    TG_RUN(test_recheck_failure_trusts_admission);
    TG_RUN(test_kill_waits_for_this_watch_scan);
    TG_RUN(test_late_tick);
    TG_RUN(test_sample_error);
    TG_RUN(test_loop_signal_stops);
    TG_RUN(test_loop_trigger_then_stop);
    TG_RUN(test_trigger_open_failure);
    TG_RUN(test_process_kill_then_escalate);
    TG_RUN(test_process_holds_for_grace_candidate);
    TG_RUN(test_process_no_escalate_unknown_instance);
    TG_RUN(test_process_no_escalate_after_protected_seen);
    TG_RUN(test_process_kill_then_calm);
    TG_RUN(test_process_gone_at_kill);
    TG_RUN(test_process_not_dominant_kills_whole);
    TG_RUN(test_process_dry_run);
    TG_RUN(test_scope_cgroup);
    TG_RUN(test_whole_kill_is_rechecked);
    TG_RUN(test_pick_timeout_uses_admission);

    {
        char cmd[128];

        snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
        if (system(cmd) != 0)
            fprintf(stderr, "임시 디렉터리 정리 실패: %s\n", root);
    }
    return tg_test_finish();
}
