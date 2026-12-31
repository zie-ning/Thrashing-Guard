/*
 * killer.h - memory.oom.group으로 묶인 cgroup의 종료
 *
 * 보통은 프로세스 하나만 종료한다(tg_pidfd_signal). 그 프로세스의 cgroup이나 상위 cgroup에
 * memory.oom.group=1이 있으면 운영자가 "함께 죽어야 한다"고 밝힌 것이므로 그 cgroup을 통째로 종료한다.
 * 커널 OOM killer도 이 설정을 따른다. 이유는 docs/design/process-target.md 3.3절에 있다.
 *
 * dry-run은 이 함수들이 모른다. 힙 할당과 stdio를 쓰지 않는다.
 */
#ifndef TG_KILLER_H
#define TG_KILLER_H

#include <stdint.h>

/*
 * pid가 속한 경로에서 memory.oom.group=1인 가장 위의 cgroup을 찾아 연다. 호출자가 fd를 닫는다.
 * cg_root_fd는 cgroup v2의 마운트 위치다. 묶음이 없으면 -ENOENT, 그 밖의 실패도 음수 errno다.
 */
int tg_oom_group_open(int proc_fd, uint64_t pid, int cg_root_fd);

/*
 * cg_fd의 cgroup.kill에 "1"을 쓴다. 커널이 하위 cgroup까지 모든 프로세스에 SIGKILL을 보낸다(리눅스 5.14
 * 이상). 성공은 신호를 전달했다는 뜻이고 프로세스가 사라졌다는 뜻이 아니다.
 * cgroup.kill이 없으면(커널 5.14 미만) -ENOTSUP, 그 밖의 실패는 음수 errno다.
 */
int tg_kill_cgroup(int cg_fd);

#endif /* TG_KILLER_H */
