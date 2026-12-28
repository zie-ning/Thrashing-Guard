/*
 * engine.h - 트리거와 틱을 처리하는 엔진 (poll과 신호는 모른다)
 *
 * 이벤트 루프(loop.c)가 "트리거가 왔다", "다음 틱 시각이 되었다"를 알려 주면, 엔진은
 *   샘플 수집 -> 판단 함수 -> 결정 처리(로그, 종료 실행, 정책 기록)
 * 를 한다. 시각을 인자로 받아서 실제 시계와 poll 없이 단위 테스트할 수 있다.
 *
 * 종료 단위(kill_scope=process)면 고른 cgroup 안에서 원인 프로세스 하나만 종료하고, 확실하지 않으면 통째로
 * 종료한다. 하나만 종료한 뒤에는 확인 구간을 두어 그래도 스래싱이면 같은 cgroup을 쿨다운 없이 통째로 종료한다.
 * 흐름은 docs/design/process-kill.md에 있다.
 *
 * 로그는 메인 스레드(이 엔진을 부르는 스레드)만 쓴다. 로그는 사건과 요약 단위로만 남긴다
 * (트리거, 건너뜀, 진정, 종료, 지연 경고). 샘플마다 남기지 않는다.
 *
 * 힙 할당을 하지 않는다. 구조체가 크므로(수십 KiB) 호출자가 정적으로 둔다.
 */
#ifndef TG_ENGINE_H
#define TG_ENGINE_H

#include <stdbool.h>
#include <stdint.h>

#include "config.h"
#include "judge.h"
#include "log.h"
#include "policy.h"
#include "sample.h"
#include "scanner.h"

struct tg_engine_stats {
    uint64_t triggers;
    uint64_t ticks;
    uint64_t skips;
    uint64_t calms;
    uint64_t kills;        /* 실제로 종료한 횟수(cgroup.kill과 프로세스 하나 모두) */
    uint64_t dry_kills;    /* dry-run으로 가상 종료한 횟수 */
    uint64_t kill_errors;  /* 종료 실행에 실패한 횟수 */
    uint64_t proc_kills;   /* 그중 프로세스 하나만 종료한 횟수(dry-run 포함) */
    uint64_t escalations;  /* 하나만 종료한 뒤 같은 cgroup을 통째로 확대한 횟수(dry-run 포함) */
    uint64_t max_pick_ns;  /* 종료 직전에 프로세스 정보(보호 확인 포함)를 읽는 데 걸린 최대 시간 */
    uint64_t sample_errors;
    uint64_t cand_read_errors; /* 후보의 memory.current를 읽지 못한 횟수(사라진 cgroup은 빼고 센다) */
    uint64_t late_ticks;   /* 예정보다 1틱 이상 늦은 횟수 */
    uint64_t max_delay_ns; /* 예정 시각보다 늦은 최대 시간 */
};

struct tg_engine {
    const struct tg_config *cfg;
    struct tg_judge judge;
    struct tg_policy policy;
    struct tg_log *log;
    struct tg_scanner *scanner;
    struct tg_reader reader;
    struct tg_sample_buf sbuf;
    int parent_fd; /* target_parent 디렉터리. 종료 실행의 기준 */
    int proc_fd;   /* /proc. -1이면 프로세스 단위 종료를 쓸 수 없다(통째 종료만) */
    char cg_parent[TG_CFG_PATH_CAP]; /* target_parent의 cgroup 루트 기준 경로. 루트면 빈 문자열 */
    uint64_t pick_budget_ns;         /* 종료 직전 프로세스 정보 읽기와 보호 확인의 시간 예산 */

    /* 하나만 종료한 뒤의 확인 구간 */
    struct {
        bool active;
        char name[TG_TARGET_NAME_CAP]; /* 하나를 종료한 cgroup */
        uint64_t kill_ns;              /* 종료 시각. 확인이 끝나면 이 시각으로 정책에 1회 기록한다 */
        uint64_t until_ns;             /* 이때까지 결론이 안 나면 확인을 끝낸다 */
        bool have_id;                  /* 아래 신원을 읽었다 */
        bool saw_protected;            /* 하나를 고를 때 그 cgroup에서 보호 프로세스를 봤다. 확대 직전 확인을 끝내지 못하면 확대하지 않는다 */
        uint64_t dev, ino;             /* 종료한 cgroup의 memory.current. 같은 이름의 새 cgroup과 구별한다 */
    } confirm;

    bool watching;
    bool delay_warned; /* 이번 관찰에서 지연 경고를 이미 남겼다 */
    bool error_warned; /* 이번 관찰에서 샘플 읽기 실패를 이미 알렸다 */
    bool skipped_warned; /* 이번 관찰에서 후보 표가 가득 찬 것을 이미 알렸다 */
    bool holding; /* 남은 1등의 유예를 기다리는 중이다. 같은 건너뜀 로그를 되풀이하지 않는다 */
    uint64_t interval_ns;
    uint64_t deadline_ns; /* 다음 틱 예정 시각 */

    struct tg_engine_stats st;
};

/*
 * cfg는 엔진보다 오래 살아야 한다. psi_path, io_path, meminfo_path는 보통 /proc/... 이고 테스트에서 바꾼다.
 * io_path를 열지 못하거나 cfg->io_full_pct가 0이면 io 경로 없이 시작한다(reader.io_fd < 0, 판단의 io 경로 꺼짐).
 * 실패하면 음수 errno이고 아무것도 열려 있지 않다.
 */
int tg_engine_init(struct tg_engine *e, const struct tg_config *cfg, struct tg_log *log,
                   struct tg_scanner *scanner, const char *psi_path, const char *io_path,
                   const char *meminfo_path);
void tg_engine_close(struct tg_engine *e);

/*
 * 프로세스 단위 종료를 켠다. proc_path는 보통 "/proc", cgroup_root는 cgroup v2 마운트 위치("/sys/fs/cgroup")다.
 * target_parent가 cgroup_root 아래가 아니면 -EXDEV, /proc을 열지 못하면 음수 errno이고 통째 종료만 한다.
 * 부르지 않으면(또는 kill_scope=cgroup이면) 통째 종료만 한다.
 */
int tg_engine_enable_process_kill(struct tg_engine *e, const char *proc_path, const char *cgroup_root);

/* 커널 트리거가 발화했다. 이미 관찰 중이면 무시한다. 첫 틱은 바로 처리하도록 예정한다. */
void tg_engine_trigger(struct tg_engine *e, uint64_t now_ns);

/* 틱 시각이 되었다. 관찰 중이 아니면 아무것도 하지 않는다. */
void tg_engine_tick(struct tg_engine *e, uint64_t now_ns);

static inline bool tg_engine_watching(const struct tg_engine *e)
{
    return e->watching;
}

static inline uint64_t tg_engine_deadline(const struct tg_engine *e)
{
    return e->deadline_ns;
}

/* 종료 때 통계 요약을 로그로 남긴다. */
void tg_engine_log_summary(struct tg_engine *e);

#endif /* TG_ENGINE_H */
