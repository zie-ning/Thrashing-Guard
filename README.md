# Thrashing Guard

메모리가 부족해 서버가 멈췄는데도 커널이 프로세스를 종료하지 않는 상태를 감지하고, 커널보다 먼저 원인 프로세스를 종료하는 리눅스 유저스페이스 데몬이다.

## 문제: 리클레임 스래싱 (livelock)

리눅스는 메모리가 부족해지면 OOM Killer로 프로세스를 종료해 메모리를 확보한다. 그런데 swap이 없는 서버에서는 OOM Killer가 발동하지 않은 채 시스템이 무기한 멈추는 상태(리클레임 스래싱 livelock)가 생길 수 있다. 원리는 다음과 같다.

1. swap이 없으면 프로세스가 쓰는 익명 메모리는 내보낼 곳이 없다. 커널이 회수할 수 있는 것은 디스크에 원본이 있는 페이지 캐시 뿐이다.
2. 커널은 메모리가 부족해도 페이지를 조금이라도 회수하는 데 성공하면 OOM Killer를 발동하지 않고 회수를 다시 시도한다. 새 메모리를 요구하는 프로세스가 계속 있으면 커널은 계속 조금씩 회수에 성공하므로 OOM Killer가 발동할 조건에 닿지 않는다.
3. 쫓겨난 페이지에는 실행 중인 프로세스의 코드와 라이브러리도 포함된다. 프로세스는 이 페이지가 필요해지는 순간 멈추고 디스크에서 다시 읽어 오며, 읽어 오면 다른 페이지가 다시 쫓겨난다.
4. 결과적으로 시스템은 새 일을 하지 못하고 페이지를 내보내고 다시 읽는 일만 반복한다. 디스크는 읽기로 포화되고, 모든 프로세스가 페이지를 기다리며 멈춘다. sshd 같은 필수 프로세스도 예외가 아니어서 접속조차 되지 않는다.
5. 이 반복은 스스로 끝나지 않는다. 메모리를 풀어 줄 유일한 방법은 원인 프로세스의 종료인데, 커널은 아직 회수에 성공하고 있다고 보아 종료하지 않고, 종료를 맡길 프로세스도 멈춰 있다.

그래서 커널이 개입하기를 기다리지 않고, 사용자 공간에서 이 상태를 감지해 원인 프로세스를 먼저 종료하는 데몬을 만들었다. 이 상황을 로컬 VM(메모리 1GB, swap 없음)에서 재현했고, 5분 동안 OOM Killer가 발동하지 않는 것을 5회 모두에서 확인했다. 자세한 재현 과정은 [portfolio/README.md](portfolio/README.md)에 있다.

## 동작 방식

1. **탐지:** PSI(Pressure Stall Information) 트리거로 평소에는 `poll`로 잠들어 있다가, memory PSI가 1초 중 15%를 넘기면 깨어난다. 이후 250 ms마다 PSI와 가용 메모리를 읽어 최근 10초 평균으로 판단한다.

   | 경로 | 조건 |
   |---|---|
   | memory 경로 | memory PSI 10초 평균 10% 이상 + 가용 메모리 10% 이하 |
   | io 경로 | IO PSI 10초 평균 50% 이상 + 가용 메모리 5% 이하 |

   <img src="docs/images/detection-flow.png" alt="메모리 압박 감지 흐름도: 잠들어 있다가 1초 평균 memory PSI가 15% 이상이면 깨어나 250 ms마다 PSI와 가용 메모리를 수집하고, 스래싱이 확정되면 원인 프로세스를 찾아 종료한다. PSI가 낮아지면 다시 잠든다" width="640">

2. **선택:** 시스템의 모든 프로세스 중 보호 대상이 아니면서 전체 메모리의 10% 이상을 쓰는 것을 후보로 본다. 최근 10초 동안 메모리가 가장 많이 늘어난 것을 먼저 고르고, 늘어난 것이 없으면 사용량이 가장 큰 것을 고른다.
3. **종료:** 고른 프로세스 하나만 `pidfd`로 종료한다. 운영자가 함께 종료하라고 표시한 cgroup(`memory.oom.group`이 1)에 있으면 `cgroup.kill`로 그 cgroup 전체를 종료한다. 종료한 뒤 10초를 새로 관찰해 압박이 계속되면 다음 후보를 종료한다. 한 시간에 10회를 넘기지 않는다.

   <img src="docs/images/victim-selection-flow.png" alt="종료 프로세스 선택 흐름도: 보호 대상과 메모리 10% 미만인 프로세스를 빼고, 증가량이 가장 큰 프로세스를 고르거나 늘어난 것이 없으면 사용량이 가장 큰 프로세스를 고른다. 함께 종료하도록 묶인 cgroup에 속하면 cgroup 전체를, 아니면 그 프로세스 하나만 종료한다" width="520">

4. **보호:** systemd 본체와 systemd 기본 서비스, dbus, ssh는 데몬에 내장된 명단으로 보호한다. 지킬 서비스는 설정 `protect_match`에 이름을 적어 더하고, 서비스가 아닌 프로그램은 `protect_name`에 프로세스 이름을 적는다. `oom_score_adj`가 -1000인 프로세스도 종료하지 않는다. 다른 프로세스의 설정은 바꾸지 않는다. 보호 여부는 종료 직전에 다시 확인하고, 확인하지 못하면 종료하지 않는다([자세한 규칙](docs/design/process-target.md#4-보호)). 데몬 자신은 `mlockall`로 메모리를 고정하고, 초기화 후에는 메모리를 할당하지 않는다. 판단하는 메인 스레드는 스캔과 로그 쓰기를 다른 스레드에 맡겨 스래싱 중에도 기다리지 않는다.

설계 문서는 [docs/design/](docs/design/)에 있다.

## 검증 결과

1 GiB VM(swap 없음, 디스크 처리량 약 10.9 MB/s 제한)에서 확인했다. 종료 대상을 cgroup 단위로 고르던 이전 버전의 결과다. 감지 방식은 그대로이고, 프로세스 단위로 바꾼 뒤의 확인은 [docs/design/process-target.md](docs/design/process-target.md) 10절에 있다. 자세한 내용은 [docs/reports/M4-validation.md](docs/reports/M4-validation.md)에 있다.

- **메모리 누수(초당 4 MiB씩 증가):** 데몬을 켜면 시스템이 멈춘 뒤 18.2\~23.2초에 풀렸다. 종료하지 않는 dry-run에서는 3회 모두 5분 안에 풀리지 않았다.
- **메모리 급증(650 MiB 한 번에):** 데몬이 7.3\~12.7초에 풀었다. 커널 OOM Killer도 7\~11초에 개입해 차이는 작았고, 커널이 먼저 종료하는 경우도 있었다.
- **정상 버스트(400 MiB를 5초 쓰고 10초 쉼, 20회):** 데몬도 커널도 종료하지 않았다. 가용 메모리가 66\~83 MiB 남아 종료 조건이 충족되지 않았다.


## 구성 요소

| 경로 | 내용 |
|---|---|
| `src/common/` | `/proc`·cgroup 파서, 자기 보호, 할당 없는 문자열 조립 |
| `src/daemon/` | `thrash-guard` 데몬: 설정, 안전장치, 후보 탐색, 판단, 로그, 이벤트 루프, 종료 경로 |
| `packaging/` | 서비스 파일, 설정 예시, sshd 보호 설정 예시 |
| `security/` | 데몬에 정적 링크된 glibc의 취약점을 조회해 알리는 스크립트 |
| `tests/` | 단위 테스트와 실제 커널에서 캡처한 `/proc` fixture |
| `docs/` | 설계, 검증 방법, 실험 환경, 보고서 |
| `portfolio/` | 프로젝트 소개 문서 |

문서는 [docs/README.md](docs/README.md)에서 찾는다. 목적과 범위는 [docs/plan.md](docs/plan.md), 진행 상황은 [docs/roadmap.md](docs/roadmap.md)에 있다.

## 설치와 설정

리눅스(cgroup v2, PSI 활성, 커널 5.3 이상, systemd)가 필요하다. cgroup 전체 종료는 커널 5.14 이상에서만 되고, 그보다 낮으면 프로세스 하나만 종료한다. 저장소 최상위 폴더에서 순서대로 실행한다. 직접 빌드하지 않고 [릴리스 파일로 설치](packaging/README.md#릴리스-파일로-설치하기)할 수도 있다.

```bash
# 컴파일러(gcc)와 make를 설치한다 (Ubuntu)
sudo apt install build-essential

# 소스를 컴파일해 정적 링크 실행 파일 build/glibc/thrash-guard를 만든다
make

# 실행 파일을 시스템 관리 프로그램 위치에 복사한다 (0755: root만 수정, 누구나 실행)
sudo install -m 0755 build/glibc/thrash-guard /usr/local/sbin/thrash-guard

# 설정 파일이 없을 때만 복사한다. 직접 고친 설정은 덮어쓰지 않는다 (-D: 없는 폴더를 만든다, 0644: root만 수정)
[ -f /etc/thrash-guard/thrash-guard.conf ] || sudo install -D -m 0644 packaging/thrash-guard.conf /etc/thrash-guard/thrash-guard.conf

# 서비스 파일을 systemd가 읽는 위치에 복사한다
sudo install -m 0644 packaging/thrash-guard.service /etc/systemd/system/thrash-guard.service

# (선택) 종료 없이 판단만 먼저 보려면, 시작하기 전에 아래 줄의 맨 앞 #을 지우고 실행한다
# sudo sed -i '/^ExecStart=/s/--no-dry-run/--dry-run/' /etc/systemd/system/thrash-guard.service

# systemd가 서비스 파일을 다시 읽게 한다
sudo systemctl daemon-reload

# 부팅 시 자동 시작을 등록하고 지금 바로 시작한다
sudo systemctl enable --now thrash-guard

# 데몬의 로그를 이어서 본다 (Ctrl+C는 보기만 끝내고 데몬은 계속 돈다)
sudo journalctl -u thrash-guard -f
```

서비스는 **실제 종료 모드**로 시작하므로, 조건이 맞으면 후보를 바로 종료한다. 이미 켠 뒤에 판단만 보려면 위의 `sed` 명령을 실행하고 `sudo systemctl daemon-reload && sudo systemctl restart thrash-guard`를 실행한다. 실제 종료로 돌아갈 때는 `--dry-run`을 `--no-dry-run`으로 되돌리고 같은 명령을 실행한다.

**전체 메모리의 10% 이상을 쓰는 모든 프로세스가 종료 후보다.** 지켜야 할 큰 앱(DB 등)은 시작하기 전에 설정 파일의 `protect_match`(서비스 이름)나 `protect_name`(프로세스 이름)에 적는다. 종료 범위와 필수 프로세스 보호 설정은 [packaging/README.md](packaging/README.md)를 따른다.