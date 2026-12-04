/*
 * procpick.h - 후보 cgroup 안에서 원인 프로세스 하나 고르기
 *
 * 종료할 cgroup을 고른 뒤, 그 안(하위 cgroup 포함)의 프로세스를 한 번 훑어 "이 프로세스 하나만 죽이면
 * 되는가"를 판정한다. 확실하지 않으면 통째 종료(또는 건너뜀)를 뜻하는 판정을 돌려준다.
 * 규칙의 이유는 docs/design/process-kill.md에 있다.
 *
 *   ① memory.oom.group이 1                         -> OOM_GROUP
 *   ② 정보를 다 읽지 못함 / 시간 예산을 넘김       -> INCOMPLETE / TIMEOUT
 *   ③ 1등의 부모가 후보 cgroup 밖에 있음(메인)     -> MAIN
 *   ④ 1등이 RssAnon 합계의 절반 미만               -> NOT_DOMINANT
 *      종료할 수 있는 프로세스가 없음              -> NO_PROCESS
 *   모두 통과                                      -> ONE (pidfd를 열어 둔 채 돌려준다)
 *
 * 프로세스마다 pidfd를 먼저 연 뒤 소속(/proc/<pid>/cgroup), oom_score_adj, status(RssAnon, PPid)를 읽고,
 * pidfd로 아직 살아 있는지 확인한다. 살아 있으면 읽은 값은 그 프로세스의 것이다. 그래서 PID가 재사용되어도
 * 엉뚱한 프로세스를 고르거나 죽이지 않는다. 1등의 pidfd만 열어 두고 나머지는 바로 닫는다.
 *
 * oom_score_adj가 -1000인 프로세스는 1등 후보가 아니지만 RssAnon 합계에는 들어간다.
 * 그 사이 사라진 프로세스는 건너뛴다.
 *
 * 메인 스레드에서 판단 직후 한 번 부른다. 힙 할당과 stdio를 쓰지 않는다. 스택은 단계마다 약 2 KiB와
 * 프로세스 하나를 읽는 버퍼(4 KiB)를 쓴다.
 */
#ifndef TG_PROCPICK_H
#define TG_PROCPICK_H

#include <stdint.h>

#define TG_PICK_MAX_DEPTH 8                       /* 후보 아래로 따라 내려가는 최대 단계 (보호 확인과 같음) */
#define TG_PICK_SHARE_PCT 50                      /* ④ 1등이 합계의 이 비율 이상이어야 하나만 죽인다 */
#define TG_PICK_BUDGET_NS (1000ull * 1000000ull)  /* ② 읽기 시간 예산 1초 (임시, dry-run 측정 후 다시 정함) */

enum tg_pick_verdict {
    TG_PICK_ONE = 0,       /* 1등 하나만 종료한다 */
    TG_PICK_OOM_GROUP,     /* ① memory.oom.group=1 */
    TG_PICK_INCOMPLETE,    /* ② 읽기 실패, 깊이 상한 초과 */
    TG_PICK_TIMEOUT,       /* ② 시간 예산 초과 */
    TG_PICK_MAIN,          /* ③ 1등이 메인 프로세스 */
    TG_PICK_NOT_DOMINANT,  /* ④ 1등이 절반 미만 */
    TG_PICK_NO_PROCESS,    /* 종료할 수 있는 프로세스가 없다(비었거나 모두 보호) */
};

struct tg_pick {
    enum tg_pick_verdict verdict;
    int pidfd;           /* ONE일 때만 0 이상. tg_pick_release로 닫는다 */
    uint64_t pid;        /* 1등. 없으면 0 */
    uint64_t ppid;       /* 1등의 부모 */
    uint64_t anon_kib;   /* 1등의 RssAnon */
    uint64_t total_kib;  /* 확인한 모든 프로세스의 RssAnon 합계(보호 프로세스 포함) */
    uint32_t nproc;      /* 확인한 프로세스 수 */
    uint32_t nprotected; /* 그중 oom_score_adj=-1000인 수 */
    uint64_t elapsed_ns; /* 판정에 걸린 시간 */
    int err;             /* INCOMPLETE의 원인 errno(양수). 없으면 0 */
};

/*
 * parent_fd 아래 name cgroup을 판정한다.
 *   proc_fd  : /proc 디렉터리(테스트에서는 가짜 폴더). pidfd는 실제 PID로 연다.
 *   ref_fd   : 0 이상이면 샘플링 때 연 같은 cgroup의 memory.current. 이름으로 다시 연 cgroup이
 *              이것과 다르면(같은 이름으로 다시 만들어짐) INCOMPLETE(err=ESTALE).
 *   cg_path  : 그 cgroup의 cgroup 루트 기준 경로(예: "/system.slice/docker-1.scope").
 *              /proc/<pid>/cgroup의 "0::<경로>"와 비교해 소속을 확인한다.
 *   budget_ns: 시간 예산. 판정을 마친 시각이 예산을 넘었으면 TIMEOUT.
 * 결과는 out에 채운다. ONE이 아니면 pidfd는 -1이다.
 */
void tg_pick_process(int proc_fd, int parent_fd, const char *name, int ref_fd, const char *cg_path,
                     uint64_t budget_ns, struct tg_pick *out);

/* ONE의 pidfd를 닫는다. 여러 번 불러도 된다. */
void tg_pick_release(struct tg_pick *p);

/* 1등의 몫(100배한 %). 합계가 0이면 0 */
uint32_t tg_pick_share_x100(const struct tg_pick *p);

const char *tg_pick_verdict_name(enum tg_pick_verdict v);

/* pidfd로 신호를 보낸다. 성공 0, 실패 시 음수 errno(-ESRCH: 이미 끝났다). */
int tg_pidfd_signal(int pidfd, int sig);

#endif /* TG_PROCPICK_H */
