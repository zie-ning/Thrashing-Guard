/*
 * engine.c - 트리거와 틱 처리 구현
 *
 * 핵심 경로: 할당 금지. 이 파일의 함수는 힙과 stdio를 쓰지 않는다(로그는 링버퍼 호출).
 */
#include "engine.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include "killer.h"
#include "mono.h"
#include "procinfo.h"
#include "protect.h"

#define LATE_FACTOR 2 /* 예정보다 틱 간격의 이 배수 이상 늦으면 경고한다 (임시 기준) */
#define CHECK_BUDGET_NS (1000ull * 1000000ull) /* 묶음의 보호 확인 시간 상한 (임시) */

int tg_engine_init(struct tg_engine *e, const struct tg_config *cfg, struct tg_log *log,
                   struct tg_scanner *scanner, const char *psi_path, const char *io_path,
                   const char *meminfo_path, const char *proc_path, const char *cgroup_root)
{
    int rc;

    memset(e, 0, sizeof(*e));
    e->cfg = cfg;
    e->log = log;
    e->scanner = scanner;
    e->proc_fd = -1;
    e->cgroup_fd = -1;
    e->check_budget_ns = CHECK_BUDGET_NS;
    e->reader.psi_fd = -1;
    e->reader.io_fd = -1;
    e->reader.meminfo_fd = -1;

    e->proc_fd = open(proc_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (e->proc_fd < 0)
        return -errno;
    rc = tg_reader_open(&e->reader, psi_path, cfg->io_full_pct > 0 ? io_path : NULL, meminfo_path);
    if (rc != 0) {
        close(e->proc_fd);
        e->proc_fd = -1;
        return rc;
    }
    e->cgroup_fd = open(cgroup_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    tg_judge_init(&e->judge, cfg);
    if (e->reader.io_fd < 0)
        e->judge.io_pct = 0; /* io 압력 파일이 없으면 io 경로를 끈다 */
    tg_policy_init(&e->policy, cfg->cooldown_sec, cfg->max_kills_per_hour);
    e->interval_ns = (uint64_t)cfg->sample_interval_ms * 1000000ull;
    return 0;
}

void tg_engine_close(struct tg_engine *e)
{
    tg_reader_close(&e->reader);
    if (e->proc_fd >= 0)
        close(e->proc_fd);
    if (e->cgroup_fd >= 0)
        close(e->cgroup_fd);
    e->proc_fd = -1;
    e->cgroup_fd = -1;
}

/* ---------- 로그 ---------- */

static bool log_start(struct tg_engine *e, enum tg_log_level lv, struct tg_buf *b)
{
    return e->log != NULL && tg_log_begin(e->log, lv, b);
}

static void log_event(struct tg_engine *e, enum tg_log_level lv, const char *what)
{
    struct tg_buf b;

    if (!log_start(e, lv, &b))
        return;
    tg_buf_str(&b, what);
    tg_log_end(e->log, &b);
}

static void log_skip(struct tg_engine *e, const struct tg_decision *d)
{
    struct tg_buf b;

    if (!log_start(e, TG_LOG_INFO, &b))
        return;
    tg_buf_str(&b, "judge skip");
    tg_buf_kv_str(&b, "reason", tg_judge_reason_name(d->reason));
    tg_buf_kv_u64(&b, "sys_avg_x100", d->sys_avg_x100);
    tg_buf_kv_u64(&b, "io_avg_x100", d->io_avg_x100);
    tg_buf_kv_u64(&b, "avail_x100", d->avail_x100);
    tg_log_end(e->log, &b);
}

static void log_calm(struct tg_engine *e, const struct tg_decision *d)
{
    struct tg_buf b;

    if (!log_start(e, TG_LOG_INFO, &b))
        return;
    tg_buf_str(&b, "judge calm");
    tg_buf_kv_u64(&b, "sys_avg_x100", d->sys_avg_x100);
    tg_buf_kv_u64(&b, "io_avg_x100", d->io_avg_x100);
    tg_log_end(e->log, &b);
}

/*
 * 종료 한 줄. scope는 process(하나만) 또는 group(memory.oom.group 묶음)이다. why는 묶음인데도 하나만 종료한
 * 이유다(없으면 NULL). 한 줄의 길이 상한(TG_LOG_TEXT_CAP) 때문에 판단 근거는 다음 줄에 따로 적는다.
 */
static void log_kill(struct tg_engine *e, const struct tg_decision *d, const struct tg_cand_sample *c, int rc,
                     const char *scope, const char *why, uint64_t check_ns)
{
    struct tg_buf b;

    if (!log_start(e, rc == 0 ? TG_LOG_WARN : TG_LOG_ERR, &b))
        return;
    tg_buf_str(&b, "judge kill");
    tg_buf_kv_str(&b, "cand", c->name);
    tg_buf_kv_u64(&b, "pid", c->pid);
    tg_buf_kv_str(&b, "unit", c->unit);
    tg_buf_kv_u64(&b, "dry_run", e->cfg->dry_run ? 1 : 0);
    tg_buf_kv_i64(&b, "result", rc);
    tg_buf_kv_str(&b, "scope", scope);
    if (why != NULL)
        tg_buf_kv_str(&b, "why", why);
    tg_buf_kv_u64(&b, "check_us", check_ns / 1000ull);
    tg_log_end(e->log, &b);

    if (!log_start(e, TG_LOG_INFO, &b))
        return;
    tg_buf_str(&b, "judge cause");
    tg_buf_kv_str(&b, "path", tg_judge_path_name(d->path));
    tg_buf_kv_u64(&b, "sys_avg_x100", d->sys_avg_x100);
    tg_buf_kv_u64(&b, "io_avg_x100", d->io_avg_x100);
    tg_buf_kv_u64(&b, "avail_x100", d->avail_x100);
    tg_buf_kv_u64(&b, "max_kib", d->cand_max_bytes / 1024);
    tg_buf_kv_u64(&b, "growth_kib", d->cand_growth_bytes / 1024);
    tg_buf_kv_u64(&b, "growing", d->cand_growing ? 1 : 0);
    tg_log_end(e->log, &b);
}

/* 고른 후보를 종료 직전 확인에서 뺐다. 유예를 기다리는 동안에는 틱마다 되풀이되므로 남기지 않는다. */
static void log_reject(struct tg_engine *e, const struct tg_cand_sample *c, const char *reason)
{
    struct tg_buf b;

    if (e->holding || !log_start(e, TG_LOG_INFO, &b))
        return;
    tg_buf_str(&b, "judge skip");
    tg_buf_kv_str(&b, "reason", reason);
    tg_buf_kv_str(&b, "cand", c->name);
    tg_buf_kv_u64(&b, "pid", c->pid);
    tg_buf_kv_str(&b, "unit", c->unit);
    tg_log_end(e->log, &b);
}

/* 후보별 지표를 남겨 선택 규칙과 보호 명단을 사후에 점검할 수 있게 한다. */
static void log_candidates(struct tg_engine *e, const struct tg_sample_buf *sb)
{
    uint32_t n = 0;
    const struct tg_cand_stat *st = tg_judge_stats(&e->judge, &n);

    for (uint32_t i = 0; i < n && i < sb->s.ncand; i++) {
        struct tg_buf b;

        if (!log_start(e, TG_LOG_INFO, &b))
            return;
        tg_buf_str(&b, "judge cand");
        tg_buf_kv_str(&b, "name", sb->cand[i].name);
        tg_buf_kv_u64(&b, "pid", sb->cand[i].pid);
        tg_buf_kv_str(&b, "unit", sb->cand[i].unit);
        tg_buf_kv_u64(&b, "max_kib", st[i].max_bytes / 1024);
        tg_buf_kv_u64(&b, "growth_kib", st[i].growth_bytes / 1024);
        tg_buf_kv_u64(&b, "ready", st[i].ready ? 1 : 0);
        tg_buf_kv_u64(&b, "growing", st[i].growing ? 1 : 0);
        tg_buf_kv_u64(&b, "grace", st[i].in_grace ? 1 : 0);
        tg_buf_kv_u64(&b, "protected", st[i].is_protected ? 1 : 0);
        tg_buf_kv_u64(&b, "killed", st[i].killed ? 1 : 0);
        tg_log_end(e->log, &b);
    }
}

/* ---------- 결정 처리 ---------- */

static void remember_killed(struct tg_engine *e, const struct tg_cand_sample *c)
{
    e->killed[e->killed_next].pid = c->pid;
    e->killed[e->killed_next].first_seen_ns = c->first_seen_ns;
    e->killed_next = (e->killed_next + 1) % TG_MAX_TARGETS;
}

/* 이미 종료 신호를 보낸 후보를 표시한다. 다시 보내도 빨리 끝나지 않고 종료 횟수만 늘어난다. */
static void mark_killed(struct tg_engine *e)
{
    for (uint32_t i = 0; i < e->sbuf.s.ncand; i++) {
        struct tg_cand_sample *c = &e->sbuf.cand[i];

        for (uint32_t k = 0; k < TG_MAX_TARGETS; k++) {
            if (e->killed[k].pid == c->pid && e->killed[k].first_seen_ns == c->first_seen_ns)
                c->killed = true;
        }
    }
}

/*
 * 후보가 memory.oom.group으로 묶여 있고 통째로 종료해도 되면 그 cgroup의 fd를 돌려준다. 호출자가 닫는다.
 * 아니면 음수이고, 묶여 있는데 통째로 종료할 수 없는 경우에만 *why에 이유를 적는다.
 */
static int open_group(const struct tg_engine *e, uint64_t pid, const char **why)
{
    const struct tg_protect_extra extra = {e->cfg->protect_match, e->cfg->protect_name};
    enum tg_protect_state st;
    int fd;

    *why = NULL;
    if (e->cgroup_fd < 0)
        return -1;
    fd = tg_oom_group_open(e->proc_fd, pid, e->cgroup_fd);
    if (fd < 0) {
        if (fd != -ENOENT && fd != -ESRCH)
            *why = "group_unread";
        return -1;
    }
    st = tg_protect_cgroup(e->proc_fd, fd, pid, &extra, tg_now_ns() + e->check_budget_ns);
    if (st == TG_PROTECT_NO)
        return fd;
    *why = st == TG_PROTECT_YES ? "group_protected" : "group_unverified";
    close(fd);
    return -1;
}

/* 후보 하나를 처리한 결과 */
enum try_result {
    TRY_KILLED, /* 종료했다(dry-run 포함) */
    TRY_GONE,   /* 그 사이 스스로 끝났다. 메모리가 풀렸을 수 있다 */
    TRY_REJECT, /* 보호 대상이거나 확인하지 못했다. 다음 후보로 */
    TRY_FAILED, /* 신호를 보내지 못했다 */
};

/*
 * 후보 하나를 종료한다. 보호 여부는 스캔 결과가 아니라 지금 확인한 것을 따르고, 확인하지 못하면 종료하지 않는다.
 */
static enum try_result try_candidate(struct tg_engine *e, const struct tg_targets *t, const struct tg_decision *d)
{
    const struct tg_cand_sample *c = &e->sbuf.cand[d->cand_index];
    const struct tg_target *tgt = tg_targets_find(t, c->pid);
    bool dry = e->cfg->dry_run;
    const char *scope = "process";
    const char *why = NULL;
    const struct tg_protect_extra extra = {e->cfg->protect_match, e->cfg->protect_name};
    enum tg_protect_state st;
    uint64_t start = tg_now_ns();
    uint64_t check_ns;
    int gfd = -1;
    int rc = 0;

    if (tgt == NULL)
        return TRY_GONE; /* 샘플은 이 표로 만들었으므로 일어나지 않는다 */

    st = tg_protect_process(e->proc_fd, c->pid, &extra, NULL, 0);
    if (st == TG_PROTECT_NO)
        gfd = open_group(e, c->pid, &why);
    /* 여기까지 살아 있으면 PID가 재사용되지 않았고, 위에서 읽은 것은 모두 이 프로세스의 것이다 */
    if (tg_pidfd_signal(tgt->pidfd, 0) == -ESRCH)
        st = TG_PROTECT_GONE;
    else if (st == TG_PROTECT_GONE)
        st = TG_PROTECT_UNKNOWN; /* 살아 있는데 파일이 없다 */
    check_ns = tg_now_ns() - start;
    if (check_ns > e->st.max_check_ns)
        e->st.max_check_ns = check_ns;

    if (st != TG_PROTECT_NO) {
        if (gfd >= 0)
            close(gfd);
        log_reject(e, c, st == TG_PROTECT_GONE ? "gone" : st == TG_PROTECT_YES ? "protected" : "unverified");
        return st == TG_PROTECT_GONE ? TRY_GONE : TRY_REJECT;
    }

    if (gfd >= 0) {
        rc = dry ? 0 : tg_kill_cgroup(gfd);
        close(gfd);
        if (rc == 0)
            scope = "group";
        else
            why = "group_kill_failed";
    }
    if (strcmp(scope, "process") == 0)
        rc = dry ? 0 : tg_pidfd_signal(tgt->pidfd, SIGKILL);

    if (rc == -ESRCH) {
        log_reject(e, c, "gone");
        return TRY_GONE;
    }
    log_kill(e, d, c, rc, scope, why, check_ns);
    if (rc != 0) {
        e->st.kill_errors++;
        return TRY_FAILED;
    }
    if (strcmp(scope, "group") == 0)
        e->st.group_kills++;
    if (dry) {
        e->st.dry_kills++;
    } else {
        e->st.kills++;
        remember_killed(e, c);
    }
    return TRY_KILLED;
}

/* 종료 결정을 처리한 뒤 관찰을 어떻게 할지 */
enum kill_next {
    KILL_END,     /* 관찰을 끝낸다 */
    KILL_RESTART, /* 새 윈도로 다시 본다 */
    KILL_HOLD,    /* 남은 1등이 유예 중이다. 윈도를 남긴 채 계속 본다 */
};

/*
 * 종료 결정을 처리한다. 고른 후보를 종료할 수 없으면 다음 후보로 넘어간다. 종료할 때마다 정책에 1회 기록한다.
 */
/* 핵심 경로: 할당 금지 */
static enum kill_next handle_kill(struct tg_engine *e, const struct tg_targets *t, struct tg_decision *d,
                                  uint64_t now_ns)
{
    uint32_t exclude = 0;

    for (;;) {
        int32_t next;

        switch (try_candidate(e, t, d)) {
        case TRY_KILLED:
            tg_policy_record_kill(&e->policy, now_ns);
            /* dry-run은 실제로 풀리지 않는다. 이어서 보면 실제로는 종료하지 않을 다음 후보까지 기록하게 된다 */
            if (e->cfg->dry_run)
                return KILL_END;
            e->confirming = true;
            return KILL_RESTART;
        case TRY_GONE:
            return KILL_RESTART;
        case TRY_FAILED:
            return KILL_END; /* 권한이 없는 것이라 다른 후보도 마찬가지다. 다음 관찰에서 다시 시도한다 */
        case TRY_REJECT:
            break;
        }

        exclude |= 1u << (uint32_t)d->cand_index;
        next = tg_judge_next(&e->judge, exclude, d);
        if (next >= 0)
            continue;
        if (next == TG_NEXT_HOLD) {
            if (!e->holding) {
                e->holding = true;
                e->st.skips++;
                log_event(e, TG_LOG_INFO, "judge skip reason=grace");
            }
            return KILL_HOLD;
        }
        e->st.skips++;
        log_event(e, TG_LOG_INFO, "judge skip reason=no_killable");
        return KILL_END;
    }
}

/*
 * 판단에 넘길 정책. 종료한 뒤 여전히 스래싱이면 쿨다운을 기다리지 않는다. 시간당 상한은 그대로 지킨다.
 */
static struct tg_policy policy_now(const struct tg_engine *e)
{
    struct tg_policy p = e->policy;

    if (e->confirming)
        p.cooldown_sec = 0;
    return p;
}

void tg_engine_trigger(struct tg_engine *e, uint64_t now_ns)
{
    if (e->watching)
        return;
    e->st.triggers++;
    tg_judge_trigger(&e->judge);
    e->watching = true;
    e->delay_warned = false;
    e->error_warned = false;
    e->skipped_warned = false;
    e->holding = false;
    e->confirming = false;
    e->deadline_ns = now_ns; /* 첫 샘플을 바로 찍어 PSI 기준점을 잡는다 */
    tg_scanner_watch(e->scanner, true); /* 후보를 바로 찾게 한다 */
    log_event(e, TG_LOG_INFO, "trigger watch start");
}

static void warn_late(struct tg_engine *e, uint64_t delay_ns)
{
    struct tg_buf b;

    if (!log_start(e, TG_LOG_WARN, &b))
        return;
    tg_buf_str(&b, "loop late");
    tg_buf_kv_u64(&b, "delay_ms", delay_ns / 1000000ull);
    tg_buf_kv_u64(&b, "interval_ms", e->interval_ns / 1000000ull);
    tg_log_end(e->log, &b);
}

static void warn_sample_error(struct tg_engine *e, int rc)
{
    struct tg_buf b;

    if (!log_start(e, TG_LOG_WARN, &b))
        return;
    tg_buf_str(&b, "sample read failed");
    tg_buf_kv_i64(&b, "errno", -rc);
    tg_log_end(e->log, &b);
}

/* 핵심 경로: 할당 금지 */
void tg_engine_tick(struct tg_engine *e, uint64_t now_ns)
{
    const struct tg_targets *t;
    struct tg_decision d;
    uint64_t delay = now_ns > e->deadline_ns ? now_ns - e->deadline_ns : 0;
    int rc;

    if (!e->watching)
        return;
    e->st.ticks++;

    if (delay > e->st.max_delay_ns)
        e->st.max_delay_ns = delay;
    if (delay >= LATE_FACTOR * e->interval_ns) {
        e->st.late_ticks++;
        if (!e->delay_warned) {
            e->delay_warned = true;
            warn_late(e, delay);
        }
    }

    t = tg_scanner_acquire(e->scanner);
    if (t->skipped > 0 && !e->skipped_warned) {
        struct tg_buf b;

        e->skipped_warned = true;
        if (log_start(e, TG_LOG_WARN, &b)) {
            tg_buf_str(&b, "targets full");
            tg_buf_kv_u64(&b, "max", TG_MAX_TARGETS);
            tg_buf_kv_u64(&b, "skipped", t->skipped);
            tg_log_end(e->log, &b);
        }
    }
    rc = tg_sample_collect(&e->reader, t, now_ns, &e->sbuf);
    if (rc != 0) {
        e->st.sample_errors++;
        if (!e->error_warned) {
            e->error_warned = true;
            warn_sample_error(e, rc);
        }
    } else {
        uint64_t total_kib = e->sbuf.s.mem_total_bytes / 1024;
        struct tg_policy pol = policy_now(e);

        e->st.cand_read_errors += e->sbuf.read_failed;
        /* 후보 표의 크기 기준을 지금의 MemTotal에 맞춘다(judge의 크기 자격과 같은 올림) */
        if (total_kib > 0)
            tg_scanner_set_min_bytes(e->scanner, (total_kib * e->cfg->min_size_pct + 99) / 100 * 1024);
        /* 이번 관찰에서 시작한 스캔이 끝나기 전에는 종료 대상을 정하지 않는다. 샘플은 그동안에도 쌓는다 */
        if (!tg_scanner_checked(e->scanner, t))
            e->sbuf.s.targets_stale = true;
        /* 열지 못한 후보가 있으면 원인이 빠져 있을 수 있다. 윈도 길이까지만 기다린다 */
        if (tg_scanner_incomplete(t, now_ns, (uint64_t)e->cfg->sustain_sec * 1000000000ull))
            e->sbuf.s.targets_stale = true;
        mark_killed(e);
        d = tg_judge_tick(&e->judge, &e->sbuf.s, &pol);
        /* 종료한 뒤 새 윈도가 찼는데 스래싱이 아니면 풀린 것이다. 이제부터는 쿨다운을 적용한다 */
        if (d.window_full && d.path == TG_PATH_NONE)
            e->confirming = false;
        switch (d.kind) {
        case TG_J_WATCHING:
            break;
        case TG_J_SKIP:
            e->holding = false;
            e->st.skips++;
            log_skip(e, &d);
            if (d.reason == TG_R_NO_KILLABLE)
                log_candidates(e, &e->sbuf);
            break;
        case TG_J_KILL: {
            bool was_holding = e->holding;
            enum kill_next next = handle_kill(e, t, &d, now_ns);

            if (next != KILL_HOLD || !was_holding)
                log_candidates(e, &e->sbuf);
            if (next == KILL_RESTART) {
                /* 종료 전 기록을 버리고 새 윈도로 다시 본다 */
                tg_judge_restart(&e->judge);
            } else if (next == KILL_END) {
                e->watching = false;
            }
            if (next != KILL_HOLD)
                e->holding = false;
            break;
        }
        case TG_J_IDLE:
            if (d.reason == TG_R_CALM) {
                e->st.calms++;
                log_calm(e, &d);
            }
            e->watching = false;
            break;
        }
    }
    tg_scanner_release(e->scanner);

    if (e->watching) {
        uint64_t next = e->deadline_ns + e->interval_ns;

        /* 많이 밀렸으면 따라잡으려고 연달아 읽지 않는다. 윈도 칸이 시간을 대표하지 못하게 되기 때문이다. */
        if (next <= now_ns)
            next = now_ns + e->interval_ns;
        e->deadline_ns = next;
    } else {
        tg_scanner_watch(e->scanner, false);
    }
}

void tg_engine_log_summary(struct tg_engine *e)
{
    struct tg_buf b;

    if (!log_start(e, TG_LOG_INFO, &b))
        return;
    tg_buf_str(&b, "stats");
    tg_buf_kv_u64(&b, "triggers", e->st.triggers);
    tg_buf_kv_u64(&b, "ticks", e->st.ticks);
    tg_buf_kv_u64(&b, "skips", e->st.skips);
    tg_buf_kv_u64(&b, "calms", e->st.calms);
    tg_buf_kv_u64(&b, "kills", e->st.kills);
    tg_buf_kv_u64(&b, "dry_kills", e->st.dry_kills);
    tg_buf_kv_u64(&b, "group_kills", e->st.group_kills);
    tg_buf_kv_u64(&b, "kill_errors", e->st.kill_errors);
    tg_buf_kv_u64(&b, "sample_errors", e->st.sample_errors);
    tg_buf_kv_u64(&b, "late_ticks", e->st.late_ticks);
    tg_buf_kv_u64(&b, "max_delay_ms", e->st.max_delay_ns / 1000000ull);
    tg_buf_kv_u64(&b, "max_check_us", e->st.max_check_ns / 1000ull);
    tg_log_end(e->log, &b);

    /* 한 줄의 길이 상한(TG_LOG_TEXT_CAP)에 걸리지 않도록 스캔 통계는 따로 적는다 */
    if (!log_start(e, TG_LOG_INFO, &b))
        return;
    tg_buf_str(&b, "scan stats");
    tg_buf_kv_u64(&b, "scans", atomic_load(&e->scanner->scans));
    tg_buf_kv_u64(&b, "scan_errors", atomic_load(&e->scanner->scan_errors));
    tg_buf_kv_u64(&b, "open_errors", atomic_load(&e->scanner->open_errors));
    tg_buf_kv_u64(&b, "max_scan_us", atomic_load(&e->scanner->max_scan_us));
    tg_buf_kv_u64(&b, "cand_read_errors", e->st.cand_read_errors);
    tg_log_end(e->log, &b);
}
