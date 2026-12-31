/*
 * envcheck.h - 시작 시 실행 환경 점검
 *
 * 종료 단계에서야 드러나는 환경 문제(cgroup v2가 아님, pidfd 없음)를 시작할 때 미리 알린다.
 * 힙 할당과 stdio를 쓰지 않는다. 문구는 정적 문자열이다.
 */
#ifndef TG_ENVCHECK_H
#define TG_ENVCHECK_H

#include <stdbool.h>

#define TG_ENV_MAX_ISSUES 4

struct tg_env_report {
    int n;                                  /* 발견한 문제 수 */
    const char *issue[TG_ENV_MAX_ISSUES];   /* 문제 설명(정적 문자열) */
};

/*
 * cgroup_root가 cgroup v2인지, proc_path에서 이 프로세스의 cgroup v2 소속을 읽을 수 있는지, pidfd를 쓸 수
 * 있는지 확인한다. 하나라도 안 되면 보호 대상을 가리거나 종료할 수 없다. 문제가 없으면 r->n == 0.
 */
void tg_env_check(const char *cgroup_root, const char *proc_path, struct tg_env_report *r);

#endif /* TG_ENVCHECK_H */
