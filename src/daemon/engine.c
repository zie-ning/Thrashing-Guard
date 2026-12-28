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
#include <sys/stat.h>
#include <unistd.h>

#include "killer.h"
#include "mono.h"
#include "procpick.h"
#include "protect.h"

#define LATE_FACTOR 2 /* 예정보다 틱 간격의 이 배수 이상 늦으면 경고한다 (임시 기준) */
/* 확인 구간: 새 윈도가 찰 시간(sustain_sec)에 이만큼 더 기다려도 결론이 안 나면 끝낸다 (임시) */
#define CONFIRM_SLACK_NS (5ull * 1000000000ull)

int tg_engine_init(struct tg_engine *e, const struct tg_config *cfg, struct tg_log *log,
                   struct tg_scanner *scanner, const char *psi_path, const char *io_path,
                   const char *meminfo_path)
{
    int rc;

    memset(e, 0, sizeof(*e));
    e->cfg = cfg;
    e->log = log;
    e->scanner = scanner;
    e->parent_fd = -1;
    e->proc_fd = -1;
    e->pick_budget_ns = TG_PICK_BUDGET_NS;
    e->reader.psi_fd = -1;
    e->reader.io_fd = -1;
    e->reader.meminfo_fd = -1;

    e->parent_fd = open(cfg->target_parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (e->parent_fd < 0)
        return -errno;
    rc = tg_reader_open(&e->reader, psi_path, cfg->io_full_pct > 0 ? io_path : NULL, meminfo_path);
    if (rc != 0) {
        close(e->parent_fd);
        e->parent_fd = -1;
        return rc;
    }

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
    if (e->parent_fd >= 0)
        close(e->parent_fd);
    e->parent_fd = -1;
    if (e->proc_fd >= 0)
        close(e->proc_fd);
    e->proc_fd = -1;
}

int tg_engine_enable_process_kill(struct tg_engine *e, const char *proc_path, const char *cgroup_root)
{
    const char *tp = e->cfg->target_parent;
    size_t rl = strlen(cgroup_root);
    size_t rest;
    int fd;

    while (rl > 1 && cgroup_root[rl - 1] == '/')
        rl--;
    if (strncmp(tp, cgroup_root, rl) != 0 || (tp[rl] != '\0' && tp[rl] != '/'))
        return -EXDEV;
    rest = strlen(tp + rl);
    if (rest >= sizeof(e->cg_parent))
        return -ENAMETOOLONG;
    fd = open(proc_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    memcpy(e->cg_parent, tp + rl, rest + 1);
    if (e->proc_fd >= 0)
        close(e->proc_fd);
    e->proc_fd = fd;
    return 0;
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
 * 종료 한 줄. scope는 process(하나만) 또는 cgroup(통째), why는 통째로 간 이유(하나만이면 NULL).
 * pk는 프로세스 정보를 읽었을 때만 넘긴다.
 */
static void log_kill(struct tg_engine *e, const struct tg_decision *d, const char *name, int rc,
                     bool dry, const char *scope, const char *why, const struct tg_pick *pk)
{
    struct tg_buf b;

    if (!log_start(e, rc == 0 ? TG_LOG_WARN : TG_LOG_ERR, &b))
        return;
    tg_buf_str(&b, "judge kill");
    tg_buf_kv_str(&b, "cand", name);
    tg_buf_kv_u64(&b, "dry_run", dry ? 1 : 0);
    tg_buf_kv_i64(&b, "result", rc);
    tg_buf_kv_str(&b, "scope", scope);
    if (why != NULL)
        tg_buf_kv_str(&b, "why", why);
    if (pk != NULL) {
        tg_buf_kv_u64(&b, "pid", pk->pid);
        tg_buf_kv_u64(&b, "anon_kib", pk->anon_kib);
        tg_buf_kv_u64(&b, "share_x100", tg_pick_share_x100(pk));
        tg_buf_kv_u64(&b, "nproc", pk->nproc);
        tg_buf_kv_u64(&b, "pick_us", pk->elapsed_ns / 1000ull);
    }
    tg_buf_kv_str(&b, "path", tg_judge_path_name(d->path));
    tg_buf_kv_u64(&b, "sys_avg_x100", d->sys_avg_x100);
    tg_buf_kv_u64(&b, "io_avg_x100", d->io_avg_x100);
    tg_buf_kv_u64(&b, "avail_x100", d->avail_x100);
    tg_buf_kv_u64(&b, "max_bytes", d->cand_max_bytes);
    tg_buf_kv_u64(&b, "growth_bytes", d->cand_growth_bytes);
    tg_buf_kv_u64(&b, "growing", d->cand_growing ? 1 : 0);
    tg_log_end(e->log, &b);
}

/* 하나만 종료할 수 없는데, 보호 프로세스 때문에(또는 확인하지 못해) 통째로도 종료할 수 없어 건너뛴다 */
static void log_single_only_skip(struct tg_engine *e, const char *name, const char *why,
                                 const struct tg_pick *pk)
{
    struct tg_buf b;

    if (e->holding || !log_start(e, TG_LOG_INFO, &b))
        return;
    tg_buf_str(&b, "judge skip");
    tg_buf_kv_str(&b, "reason", "single_only");
    tg_buf_kv_str(&b, "cand", name);
    tg_buf_kv_str(&b, "why", why);
    if (pk != NULL) {
        tg_buf_kv_u64(&b, "pid", pk->pid);
        tg_buf_kv_u64(&b, "share_x100", tg_pick_share_x100(pk));
        tg_buf_kv_u64(&b, "pick_us", pk->elapsed_ns / 1000ull);
    }
    tg_log_end(e->log, &b);
}

/* 종료 결정 직후 후보별 지표를 남겨 선택 규칙을 사후에 점검할 수 있게 한다. */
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
        tg_buf_kv_u64(&b, "max_bytes", st[i].max_bytes);
        tg_buf_kv_u64(&b, "growth_bytes", st[i].growth_bytes);
        tg_buf_kv_u64(&b, "ready", st[i].ready ? 1 : 0);
        tg_buf_kv_u64(&b, "eligible", st[i].eligible ? 1 : 0);
        tg_buf_kv_u64(&b, "growing", st[i].growing ? 1 : 0);
        tg_buf_kv_u64(&b, "grace", st[i].in_grace ? 1 : 0);
        tg_buf_kv_u64(&b, "protected", st[i].is_protected ? 1 : 0);
        tg_log_end(e->log, &b);
    }
}

/* ---------- 결정 처리 ---------- */

/*
 * 확인 구간을 끝낸다. 하나만 종료한 것은 여기서 정책에 1회 기록한다(쿨다운은 종료 시각부터).
 * 통째로 확대한 경우도 같은 사건이므로 이 기록 하나로 센다.
 */
static void confirm_end(struct tg_engine *e, const char *outcome)
{
    struct tg_buf b;

    if (!e->confirm.active)
        return;
    if (log_start(e, TG_LOG_INFO, &b)) {
        tg_buf_str(&b, "judge confirm");
        tg_buf_kv_str(&b, "cand", e->confirm.name);
        tg_buf_kv_str(&b, "outcome", outcome);
        tg_log_end(e->log, &b);
    }
    tg_policy_record_kill(&e->policy, e->confirm.kill_ns);
    e->confirm.active = false;
}

static void confirm_start(struct tg_engine *e, const char *name, const struct tg_target *tgt,
                          uint64_t now_ns)
{
    size_t n = strnlen(name, sizeof(e->confirm.name) - 1);
    struct stat st;

    memcpy(e->confirm.name, name, n);
    e->confirm.name[n] = '\0';
    e->confirm.active = true;
    e->confirm.kill_ns = now_ns;
    e->confirm.until_ns = now_ns + (uint64_t)e->cfg->sustain_sec * 1000000000ull + CONFIRM_SLACK_NS;
    e->confirm.have_id = tgt != NULL && tgt->current_fd >= 0 && fstat(tgt->current_fd, &st) == 0;
    if (e->confirm.have_id) {
        e->confirm.dev = (uint64_t)st.st_dev;
        e->confirm.ino = (uint64_t)st.st_ino;
    }
}

/*
 * 이 후보가 확인 중인 cgroup과 같은 인스턴스인가. 이름이 같아도 그 사이 지워졌다가 다시 만들어졌으면
 * 다른 cgroup이다. 처음 신원을 읽지 못했으면 같다고 보지 않는다.
 */
static bool confirm_same(const struct tg_engine *e, const char *name, const struct tg_target *tgt)
{
    struct stat st;

    if (strcmp(e->confirm.name, name) != 0)
        return false;
    if (!e->confirm.have_id)
        return false; /* 신원을 모르면 다시 만들어진 cgroup일 수 있으므로 확대하지 않는다 */
    if (tgt == NULL || tgt->current_fd < 0 || fstat(tgt->current_fd, &st) != 0)
        return false;
    return (uint64_t)st.st_dev == e->confirm.dev && (uint64_t)st.st_ino == e->confirm.ino;
}

/* ---------- 종료 직전 보호 확인 ---------- */

/* 직전 확인을 끝내지 못했을 때 대신 쓰는, 표에 담을 때의 결과 */
static bool admitted_unprotected(const struct tg_target *tgt)
{
    return tgt != NULL && tgt->protect == TG_PROTECT_NO;
}

static void note_read_time(struct tg_engine *e, uint64_t ns)
{
    if (ns > e->st.max_pick_ns)
        e->st.max_pick_ns = ns;
}

/*
 * 프로세스를 아직 훑지 않은 cgroup을 통째로 종료해도 되는지 지금 확인한다. 시간 예산을 넘기거나 읽지
 * 못했으면 담을 때의 결과를 믿는다. 건너뛰기로 하면 매번 예산을 넘기는 서버에서 영영 종료하지 못한다.
 * saw_protected는 조금 전 하나를 종료할 때 보호 프로세스를 봤다는 뜻이다. 담을 때의 결과보다 최근이다.
 */
static bool whole_ok_now(struct tg_engine *e, const char *name, const struct tg_target *tgt, bool saw_protected)
{
    int proc_fd = e->proc_fd >= 0 ? e->proc_fd : e->scanner->proc_fd;
    uint64_t start = tg_now_ns();
    int r = tg_protect_check(proc_fd, e->parent_fd, name, start + e->pick_budget_ns);

    note_read_time(e, tg_now_ns() - start);
    if (r == TG_PROTECT_UNKNOWN)
        return !saw_protected && admitted_unprotected(tgt);
    return r == TG_PROTECT_NO;
}

/* 원인 프로세스를 고르며 훑은 결과(pk)로 통째 종료해도 되는지 정한다. 훑지 않았으면 지금 확인한다. */
static bool whole_ok_after_pick(struct tg_engine *e, const char *name, const struct tg_target *tgt,
                                const struct tg_pick *pk)
{
    if (pk->nprotected > 0)
        return false;
    switch (pk->verdict) {
    case TG_PICK_OOM_GROUP: /* 프로세스를 훑기 전에 나온 판정이다 */
        return whole_ok_now(e, name, tgt, false);
    case TG_PICK_INCOMPLETE:
    case TG_PICK_TIMEOUT:
        return admitted_unprotected(tgt);
    case TG_PICK_ONE:
    case TG_PICK_MAIN:
    case TG_PICK_NOT_DOMINANT:
    case TG_PICK_NO_PROCESS:
        break;
    }
    return true; /* 끝까지 훑었고 보호 프로세스가 없었다 */
}

/* 확인 중인 하나 종료를 기록했다고 치고 시간당 상한만 본다(쿨다운은 보지 않는다) */
static bool over_hourly_with_confirm(const struct tg_engine *e, uint64_t now_ns)
{
    struct tg_policy p = e->policy;

    p.cooldown_sec = 0;
    tg_policy_record_kill(&p, e->confirm.kill_ns);
    return tg_policy_check(&p, now_ns) == TG_POLICY_HOURLY_LIMIT;
}

static void log_hourly_hold(struct tg_engine *e, const char *name)
{
    struct tg_buf b;

    if (e->holding || !log_start(e, TG_LOG_INFO, &b))
        return;
    tg_buf_str(&b, "judge skip");
    tg_buf_kv_str(&b, "reason", tg_policy_verdict_name(TG_POLICY_HOURLY_LIMIT));
    tg_buf_kv_str(&b, "cand", name);
    tg_buf_kv_str(&b, "confirming", e->confirm.name);
    tg_log_end(e->log, &b);
}

/* cgroup을 통째로 종료한다(또는 dry-run의 가상 종료). 성공하면 0, 실패 시 음수 errno. */
static int kill_whole(struct tg_engine *e, const struct tg_targets *t, const struct tg_decision *d,
                      const char *name, const char *why, const struct tg_pick *pk)
{
    const struct tg_target *tgt = tg_targets_find(t, name);
    bool dry = e->cfg->dry_run;
    int rc = 0;

    if (dry) {
        e->st.dry_kills++;
    } else {
        /* 샘플링할 때 읽은 fd와 같은 cgroup일 때만 종료한다(같은 이름으로 다시 만들어진 경우 방지) */
        rc = tg_kill_cgroup_checked(e->parent_fd, name, tgt != NULL ? tgt->current_fd : -1);
        if (rc == 0)
            e->st.kills++;
        else
            e->st.kill_errors++;
    }
    log_kill(e, d, name, rc, dry, "cgroup", why, pk);
    return rc;
}

/* "<cg_parent>/<name>"을 만든다. 넘치면 false. */
static bool cg_path_of(const struct tg_engine *e, const char *name, char *out, size_t cap)
{
    size_t pl = strlen(e->cg_parent);
    size_t nl = strlen(name);

    if (pl + 1 + nl + 1 > cap)
        return false;
    memcpy(out, e->cg_parent, pl);
    out[pl] = '/';
    memcpy(out + pl + 1, name, nl + 1);
    return true;
}

/* 후보 하나를 처리한 결과 */
enum try_result {
    TRY_WHOLE,     /* 통째로 종료했다. rc에 결과 */
    TRY_ONE,       /* 하나만 종료했다(dry-run 포함). 확인 구간을 연다 */
    TRY_ESCALATED, /* 확인 구간 중 같은 cgroup을 통째로 종료했다. rc에 결과 */
    TRY_SKIP,      /* 처리할 수 없다(보호 때문에 통째로는 안 되고 하나만 종료하기도 안 됨). 다음 후보로 */
};

/*
 * 후보 하나를 처리한다. docs/design/process-kill.md 5절의 흐름이다.
 * 통째로 종료하기 직전에는 항상 보호 프로세스가 있는지 확인하고, 있으면 건너뛴다(scan-on-pressure.md 3절).
 */
static enum try_result try_candidate(struct tg_engine *e, const struct tg_targets *t,
                                     const struct tg_decision *d, bool confirming, uint64_t now_ns,
                                     int *rc, bool *saw_protected)
{
    const char *name = e->sbuf.cand[d->cand_index].name;
    const struct tg_target *tgt = tg_targets_find(t, name);
    bool dry = e->cfg->dry_run;
    char cg[TG_CFG_PATH_CAP + TG_TARGET_NAME_CAP + 2];
    struct tg_pick pk;
    int r;

    *rc = 0;
    *saw_protected = false;

    /* ⑤ 하나를 죽여도 안 풀렸다: 같은 cgroup이면 쿨다운 없이 통째로 확대한다 */
    if (confirming && confirm_same(e, name, tgt)) {
        if (!whole_ok_now(e, name, tgt, e->confirm.saw_protected)) {
            log_single_only_skip(e, name, "escalate", NULL);
            return TRY_SKIP;
        }
        e->st.escalations++;
        *rc = kill_whole(e, t, d, name, "escalate", NULL);
        return TRY_ESCALATED;
    }

    /*
     * 확인 중에 다른 cgroup을 고르는 것은 쿨다운 없이 허용하지만(5절 ⑤), 시간당 상한은 아직 기록 전인
     * 앞의 하나 종료까지 넣어 지킨다.
     */
    if (confirming && over_hourly_with_confirm(e, now_ns)) {
        log_hourly_hold(e, name);
        return TRY_SKIP;
    }

    if (e->cfg->kill_scope != TG_SCOPE_PROCESS || e->proc_fd < 0 ||
        !cg_path_of(e, name, cg, sizeof(cg))) {
        const char *why = e->cfg->kill_scope != TG_SCOPE_PROCESS ? "scope_cgroup" : "no_proc";

        if (!whole_ok_now(e, name, tgt, false)) {
            log_single_only_skip(e, name, why, NULL);
            return TRY_SKIP;
        }
        *rc = kill_whole(e, t, d, name, why, NULL);
        return TRY_WHOLE;
    }

    /* ①~④ */
    tg_pick_process(e->proc_fd, e->parent_fd, name, tgt != NULL ? tgt->current_fd : -1, cg,
                    e->pick_budget_ns, &pk);
    note_read_time(e, pk.elapsed_ns);
    if (pk.verdict != TG_PICK_ONE) {
        if (!whole_ok_after_pick(e, name, tgt, &pk)) {
            log_single_only_skip(e, name, tg_pick_verdict_name(pk.verdict), &pk);
            return TRY_SKIP;
        }
        *rc = kill_whole(e, t, d, name, tg_pick_verdict_name(pk.verdict), &pk);
        return TRY_WHOLE;
    }

    *saw_protected = pk.nprotected > 0;
    r = dry ? 0 : tg_pidfd_signal(pk.pidfd, SIGKILL);
    tg_pick_release(&pk);
    log_kill(e, d, name, r, dry, "process", NULL, &pk);
    if (r == 0 || r == -ESRCH) {
        /* 이미 끝났으면(-ESRCH) 메모리가 이미 풀렸을 수 있으므로 확인 구간으로 간다. 종료 수에는 넣지 않는다 */
        if (dry) {
            e->st.proc_kills++;
            e->st.dry_kills++;
        } else if (r == 0) {
            e->st.proc_kills++;
            e->st.kills++;
        }
        return TRY_ONE;
    }

    /* 그 밖의 실패(권한 등): 하나만 죽이기가 불가능하다 */
    e->st.kill_errors++;
    if (!whole_ok_after_pick(e, name, tgt, &pk))
        return TRY_SKIP;
    *rc = kill_whole(e, t, d, name, "process_kill_failed", &pk);
    return TRY_WHOLE;
}

/* 종료 결정을 처리한 뒤 관찰을 어떻게 할지 */
enum kill_next {
    KILL_END,     /* 관찰을 끝낸다 */
    KILL_CONFIRM, /* 새 윈도로 확인한다 */
    KILL_HOLD,    /* 남은 1등이 유예 중이다. 윈도를 남긴 채 계속 본다 */
};

/*
 * 종료 결정을 처리한다. 고른 후보를 처리할 수 없으면 다음 후보로 넘어간다.
 * 정책 기록: 통째 종료는 성공했을 때 1회(실패하면 다음 관찰에서 다시 시도). 하나만 종료하면 확인 구간이
 * 끝날 때 1회. 확인 구간 중 다른 cgroup을 종료하면 별개 사건이라 앞 사건을 먼저 기록한다.
 * 확인 중인데 지금 처리할 후보가 없으면 KILL_CONFIRM이다.
 */
/* 핵심 경로: 할당 금지 */
static enum kill_next handle_kill(struct tg_engine *e, const struct tg_targets *t, struct tg_decision *d,
                        uint64_t now_ns)
{
    bool confirming = e->confirm.active;
    uint32_t exclude = 0;

    for (;;) {
        const char *name = e->sbuf.cand[d->cand_index].name;
        int rc = 0;
        bool saw_protected = false;
        enum try_result r = try_candidate(e, t, d, confirming, now_ns, &rc, &saw_protected);

        switch (r) {
        case TRY_SKIP: {
            int32_t next;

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
            /* 확인 중이면 진정·확대·기한 중 하나로 끝날 때까지 지켜본다(그래야 앞 종료가 정책에 기록된다) */
            return confirming ? KILL_CONFIRM : KILL_END;
        }
        case TRY_ESCALATED:
            confirm_end(e, "escalate");
            return KILL_END;
        case TRY_WHOLE:
            if (confirming)
                confirm_end(e, "other");
            if (rc == 0)
                tg_policy_record_kill(&e->policy, now_ns);
            return KILL_END;
        case TRY_ONE:
            if (confirming)
                confirm_end(e, "other");
            confirm_start(e, name, tg_targets_find(t, name), now_ns);
            e->confirm.saw_protected = saw_protected;
            return KILL_CONFIRM;
        }
        return KILL_END;
    }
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

    /* 기한이 지난 확인은 판단 전에 끝낸다. 샘플을 못 읽은 틱에서도 마찬가지다 */
    if (e->confirm.active && now_ns >= e->confirm.until_ns)
        confirm_end(e, "timeout");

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
        d = tg_judge_tick(&e->judge, &e->sbuf.s, &e->policy);
        switch (d.kind) {
        case TG_J_WATCHING:
            break;
        case TG_J_SKIP:
            e->holding = false;
            e->st.skips++;
            log_skip(e, &d);
            break;
        case TG_J_KILL: {
            bool was_holding = e->holding;
            enum kill_next next = handle_kill(e, t, &d, now_ns);

            if (next == KILL_CONFIRM) {
                /* 하나만 종료했다: 종료 전 기록을 버리고 새 윈도로 확인한다 */
                tg_judge_trigger(&e->judge);
            } else if (next == KILL_END) {
                e->watching = false;
            }
            if (next != KILL_HOLD)
                e->holding = false;
            if (next != KILL_HOLD || !was_holding)
                log_candidates(e, &e->sbuf);
            break;
        }
        case TG_J_IDLE:
            if (d.reason == TG_R_CALM) {
                e->st.calms++;
                log_calm(e, &d);
            }
            confirm_end(e, "calm");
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
    tg_buf_kv_u64(&b, "proc_kills", e->st.proc_kills);
    tg_buf_kv_u64(&b, "escalations", e->st.escalations);
    tg_buf_kv_u64(&b, "kill_errors", e->st.kill_errors);
    tg_buf_kv_u64(&b, "sample_errors", e->st.sample_errors);
    tg_buf_kv_u64(&b, "late_ticks", e->st.late_ticks);
    tg_buf_kv_u64(&b, "max_delay_ms", e->st.max_delay_ns / 1000000ull);
    tg_buf_kv_u64(&b, "max_pick_us", e->st.max_pick_ns / 1000ull);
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
