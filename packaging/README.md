# packaging

배포용 설정 예시다. 데몬은 다른 서비스의 설정을 쓰지 않으므로 사용자가 직접 설치한다.

| 파일 | 내용 |
|---|---|
| `thrash-guard.service` | 데몬 서비스 파일(실제 종료로 시작, 재시작, 자기 보호, `CPUWeight`) |
| `thrash-guard.conf` | 설정 예시(모두 기본값, 주석 처리) |
| `dropins/sshd.service.d/protect.conf` | (선택) 커널 OOM killer로부터도 sshd를 보호(`OOMScoreAdjust=-1000`). `MemoryLow=`는 효과가 입증되지 않아 주석 처리한 선택 항목 |

설계는 [docs/design/process-target.md](../docs/design/process-target.md)와 [docs/design/protection.md](../docs/design/protection.md)에 있다.

## 무엇이 종료될 수 있나

**전체 메모리의 10%(`min_size_pct`) 이상을 쓰는 모든 프로세스가 후보다.** 컨테이너, 일반 서비스, 로그인 세션을 가리지 않는다. 지키고 싶은 큰 앱(DB 등)은 반드시 보호 명단에 적는다.

```ini
# /etc/thrash-guard/thrash-guard.conf
protect_match = redis-server.service, postgresql@*.service
```

- 이름은 프로세스가 실제로 속한 서비스다. `cat /proc/<pid>/cgroup`의 경로에서 `.slice`를 건너뛰고 처음 나오는 이름을 쓴다.
- `systemd-*.service`, `dbus.service`, `dbus-broker.service`, `ssh.service`, `sshd.service`와 systemd 본체는 적지 않아도 보호한다.
- 시작 로그의 `protect builtin=...`, `protect extra=...`에서 적용된 명단을 확인한다. 먼저 `--dry-run`으로 돌려 `judge kill` 줄에 지켜야 할 프로세스가 나오지 않는지 본다.
- **컨테이너는 이름이 무작위라 명단에 적기 어렵다.** 만들 때 `--oom-score-adj=-1000`을 준다.
- 함께 종료돼야 하는 앱은 서비스에 `OOMPolicy=kill`을 적는다(cgroup의 `memory.oom.group`이 1이 된다). 그러면 cgroup을 통째로 종료한다.

이전 버전의 `target_match`, `target_parent`, `kill_scope`는 없어졌다. 설정 파일에 남아 있으면 시작을 거부하므로 지운다.

## 커널 OOM killer로부터도 지키기

보호 명단은 이 데몬만 안다. 커널 OOM killer로부터도 지키려면 서비스 설정에 `OOMScoreAdjust=-1000`을 적는다. 데몬도 이 값을 보고 종료하지 않는다.
스래싱 중 메모리가 쫓겨나지 않게 하는 `MemoryLow=`/`MemoryMin=`은 선택이다. VM 실험에서는 효과가 없었고 크기를 직접 정해야 하며 부모 slice까지 설정해야 해서 기본으로 권하지 않는다(설계: [docs/design/protection.md](../docs/design/protection.md) 2.2절).
로그·관측 에이전트(journald, SSM Agent, CloudWatch Agent 등)는 환경마다 달라서 같은 방식으로 직접 작성한다.

## glibc 보안 업데이트

데몬은 glibc를 정적 링크한다. **서버의 glibc를 업데이트해도 이미 빌드한 데몬에는 적용되지 않으므로 다시 빌드해 설치한다.** Dependabot은 이것을 알려 주지 않는다.

1. [Ubuntu 보안 공지](https://ubuntu.com/security/notices)([RSS](https://ubuntu.com/security/notices/rss.xml))에서 빌드하는 Ubuntu 버전의 glibc 공지를 확인한다.
2. 빌드하는 컴퓨터의 `libc6-dev`를 공지에 적힌 수정 버전 이상으로 올린다.
3. 다시 빌드해 설치하고 데몬을 재시작한다. glibc만 바뀌면 `make`가 다시 빌드하지 않으므로 `make clean`이 필요하다.

```bash
sudo apt-get update && sudo apt-get install --only-upgrade libc6-dev
dpkg-query -W libc6-dev   # 수정 버전 이상인지 확인
make clean && make
sudo install -m 0755 build/glibc/thrash-guard /usr/local/sbin/thrash-guard
sudo systemctl restart thrash-guard
```

musl로 빌드했다면(`make LIBC=musl`) `musl-dev`를 같은 방법으로 올리고 `build/musl/thrash-guard`를 설치한다.
