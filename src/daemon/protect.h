/*
 * protect.h - 종료하지 않을 프로세스 판정
 *
 * 다른 프로세스의 설정은 읽기만 하고 바꾸지 않는다. 다음 중 하나면 보호한다(docs/design/process-target.md 4절).
 *   - PID 1과 데몬 자신
 *   - 기본 명단(TG_PROTECT_BUILTIN)이나 설정의 protect_match에 있는 서비스의 프로세스
 *   - 이름이 설정의 protect_name에 있는 프로세스(docs/design/protect-name.md)
 *   - oom_score_adj가 -1000인 프로세스. 커널 OOM killer가 절대 고르지 않는 값이다
 *
 * 서비스는 /proc/<pid>/cgroup의 경로에서 알아낸다. 프로세스 이름과 달리 프로그램이 스스로 바꿀 수 없어서 기본
 * 명단은 서비스로만 확인한다.
 * 힙 할당과 stdio를 쓰지 않는다.
 */
#ifndef TG_PROTECT_H
#define TG_PROTECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * 기본 명단. /system.slice 아래에만 적용한다(systemd-nspawn@*.service 같은 컨테이너는 machine.slice에 있다).
 * 사용자별 systemd(user@*.service의 init.scope)는 넣지 않는다. 사용자가 자기 앱을 그 안으로 옮길 수 있다.
 */
#define TG_PROTECT_BUILTIN "systemd-*.service,dbus.service,dbus-broker.service,ssh.service,sshd.service"

#define TG_UNIT_CAP 80             /* 로그용 서비스 이름 용량. docker-<64자>.scope가 들어간다 */
#define TG_PROTECT_MAX_DEPTH 8     /* 묶음 종료 전에 따라 내려가는 하위 cgroup의 최대 단계 (임시) */

/* 설정으로 더한 보호 명단. 비어 있으면 ""이고 NULL은 안 된다 */
struct tg_protect_extra {
    const char *match; /* protect_match: 서비스 이름 */
    const char *name;  /* protect_name: 프로세스 이름(/proc/<pid>/comm) */
};

enum tg_protect_state {
    TG_PROTECT_NO = 0,
    TG_PROTECT_YES,
    TG_PROTECT_UNKNOWN, /* 끝까지 확인하지 못했다 */
    TG_PROTECT_GONE,    /* 프로세스가 끝났다 */
};

/*
 * cgroup 경로(예: "/system.slice/ssh.service")로만 판정한다. match는 protect_match("" 가능, NULL은 안 된다).
 * unit이 NULL이 아니면 서비스 이름을 적는다. 이름은 맨 앞부터 ".slice"를 건너뛰고 처음 나오는 요소다. 맨 뒤를
 * 쓰면 컨테이너나 일반 사용자가 같은 이름의 cgroup을 만들어 보호받을 수 있다. 없으면 "-"다.
 */
bool tg_protect_path(const char *path, size_t len, const char *match, char *unit, size_t unit_cap);

/* /proc/<pid>/cgroup 내용에서 cgroup v2 줄("0::<경로>")의 경로를 찾는다. 없으면 false. */
bool tg_cgroup_path(const char *buf, size_t len, const char **path, size_t *plen);

/* 프로세스 하나를 판정한다. unit은 위와 같다(NULL 가능). 읽는 사이 PID가 재사용됐는지는 호출자가 확인한다. */
enum tg_protect_state tg_protect_process(int proc_fd, uint64_t pid, const struct tg_protect_extra *extra,
                                         char *unit, size_t unit_cap);

/*
 * cgroup(하위 포함)을 통째로 종료해도 되는지 확인한다. 보호할 프로세스가 하나라도 있으면 YES다.
 * want_pid를 그 안에서 보지 못했으면 다른 cgroup이거나 그 사이 옮겨진 것이므로 UNKNOWN이다.
 * deadline_ns(단조 시각)를 넘겨도 UNKNOWN이다. 시각은 프로세스와 폴더 사이에서만 보므로 조금 넘을 수 있다.
 */
enum tg_protect_state tg_protect_cgroup(int proc_fd, int cg_fd, uint64_t want_pid,
                                        const struct tg_protect_extra *extra, uint64_t deadline_ns);

#endif /* TG_PROTECT_H */
