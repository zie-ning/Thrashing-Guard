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
# 서비스 이름
protect_match = redis-server.service, postgresql@*.service
# 프로세스 이름
protect_name = myserver, worker-*
```

- `protect_match`에는 프로세스가 실제로 속한 서비스를 적는다. `cat /proc/<pid>/cgroup`의 경로에서 `.slice`를 건너뛰고 처음 나오는 이름을 쓴다.
- `protect_name`은 터미널이나 스크립트로 직접 실행한 프로그램에 쓴다. `cat /proc/<pid>/comm`에 나오는 이름을 적는다(15바이트까지). 이름이 같으면 모두 보호되므로 `java`, `python3`처럼 여러 앱이 함께 쓰는 이름은 적지 않고, 그런 앱은 서비스로 등록한다([자세한 규칙](../docs/design/protect-name.md)).
- `systemd-*.service`, `dbus.service`, `dbus-broker.service`, `ssh.service`, `sshd.service`와 systemd 본체는 적지 않아도 보호한다.
- 시작 로그의 `protect builtin=...`, `protect extra=...`, `protect name=...`에서 적용된 명단을 확인한다. 먼저 `--dry-run`으로 돌려 `judge kill` 줄에 지켜야 할 프로세스가 나오지 않는지 본다.
- **컨테이너의 cgroup 이름은 무작위라 `protect_match`에 적기 어렵다.** 컨테이너 안의 프로세스 이름을 `protect_name`에 적거나, 만들 때 `--oom-score-adj=-1000`을 준다.
- 함께 종료돼야 하는 앱은 서비스에 `OOMPolicy=kill`을 적는다(cgroup의 `memory.oom.group`이 1이 된다). 그러면 cgroup을 통째로 종료한다.

이전 버전의 `target_match`, `target_parent`, `kill_scope`는 없어졌다. 설정 파일에 남아 있으면 시작을 거부하므로 지운다.

## 커널 OOM killer로부터도 지키기

보호 명단은 이 데몬만 안다. 커널 OOM killer로부터도 지키려면 서비스 설정에 `OOMScoreAdjust=-1000`을 적는다. 데몬도 이 값을 보고 종료하지 않는다.
스래싱 중 메모리가 쫓겨나지 않게 하는 `MemoryLow=`/`MemoryMin=`은 선택이다. VM 실험에서는 효과가 없었고 크기를 직접 정해야 하며 부모 slice까지 설정해야 해서 기본으로 권하지 않는다(설계: [docs/design/protection.md](../docs/design/protection.md) 2.2절).
로그·관측 에이전트(journald, SSM Agent, CloudWatch Agent 등)는 환경마다 달라서 같은 방식으로 직접 작성한다.

## 릴리스 파일로 설치하기

[릴리스](https://github.com/zie-ning/Thrashing-Guard/releases)의 실행 파일은 glibc까지 정적 링크되어 있어 서버의 Ubuntu 버전과 관계없이 같은 파일을 쓴다(x86-64). 파일 이름 `thrash-guard-glibc-<버전>`은 들어 있는 glibc의 버전이다. 맨 위의 최신 버전을 쓴다.

```bash
# 릴리스 페이지에서 고른 파일의 주소
url=https://github.com/zie-ning/Thrashing-Guard/releases/download/<태그>/thrash-guard-glibc-<버전>
curl -fL -o thrash-guard "$url"
sudo install -m 0755 thrash-guard /usr/local/sbin/thrash-guard
sudo systemctl restart thrash-guard
```

처음 설치할 때는 마지막 줄 대신 [README](../README.md#설치와-설정)의 순서대로 설정 파일과 서비스 파일을 복사하고 시작한다. 서버가 여러 대면 한 대에 먼저 설치해 본다.

## 릴리스 만들기

`main`에 머지된 커밋에 `v`로 시작하는 태그를 올리면 GitHub Actions가 최신 glibc로 빌드하고, 단위 테스트와 VM 검증을 통과하면 릴리스를 만든다.

```bash
git fetch origin
git tag v0.1.0 origin/main
git push origin v0.1.0
```

태그는 `v1.2.3` 형태로 쓴다. glibc 수정판이 나오면 마지막 자리를 올려 자동으로 릴리스하기 때문이다.

## glibc 취약점 알림

glibc를 정적 링크하므로 **서버의 glibc를 업데이트해도 데몬에는 적용되지 않는다.** 그래서 GitHub Actions가 매일 최신 릴리스에 든 glibc의 취약점을 조회한다.

| 상황 | 자동으로 하는 일 | 알림 | 사람이 할 일 |
|---|---|---|---|
| 수정판이 나왔다 | `main`을 새 glibc로 빌드·검증해 새 버전을 릴리스한다. 고친 공지는 릴리스 노트에 적는다 | 릴리스 메일 | 서버에 설치한다 |
| 수정판이 나왔지만 빌드나 검증에 실패했다 | 릴리스하지 않는다 | `glibc-security` 이슈 | 원인을 보고 실패한 작업만 다시 실행한다 |
| 수정판이 없고 심각도(Ubuntu 기준)가 high 이상이거나 미정이다 | 없음 | `glibc-security` 이슈 | 데몬이 영향을 받는지 확인한다 |

- **메일을 받으려면** 저장소의 Watch에서 All Activity를 고르거나 Custom에서 Issues와 Releases를 고르고, GitHub 알림 설정에서 Watching의 Email을 켠다.
- 자동 릴리스에는 이전 릴리스 뒤에 `main`에 머지된 변경도 함께 들어간다. 무엇이 들어갔는지는 릴리스 노트에 있다.
- 같은 취약점은 다시 이슈로 알리지 않는다. 이슈를 닫아도 되지만, 삭제하면 기록이 없어져 다시 알린다.
- 가장 최근 릴리스만 조회한다. 직접 빌드한 데몬이나 이전 릴리스를 쓰는 서버는 알 수 없다.
- 공개 저장소에 60일 동안 활동이 없으면 GitHub이 정기 실행을 끈다. Actions 화면에서 다시 켠다.
