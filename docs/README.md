# 문서 안내

Thrash Guard의 문서 색인이다. 처음 읽는다면 **plan, design, validation** 순서를 권한다.

## 프로젝트

| 문서 | 내용 |
|---|---|
| [plan.md](plan.md) | 무엇을, 왜 하는가: 목적, 배경, 범위 |
| [roadmap.md](roadmap.md) | 개략적인 진행 순서와 현재 상태, 미결 사항, 작업 규칙 |

## 설계: 어떻게 만드는가

| 문서 | 내용 |
|---|---|
| [design/overview.md](design/overview.md) | 데몬 설계의 핵심: 언제 개입하고, 누구를 종료하고, 어떻게 종료하는가 |
| [design/victim-selection.md](design/victim-selection.md) | 희생자 선택: 왜 압력이 아니라 사용량인가, 규칙, 예시, 대안, 한계 |
| [design/protection.md](design/protection.md) | 보호 설계: 필수 프로세스 보호, 데몬 자기 보호, 후보 스캔 구조 |
| [design/candidate-table.md](design/candidate-table.md) | 후보 표에 큰 후보만 담기: 32칸 초과 문제, 규칙, 유예, 감수하는 것 |
| [design/scan-on-pressure.md](design/scan-on-pressure.md) | 압박 신호 뒤에만 후보 찾기: 스캔 시점, 종료 직전 보호 확인 |
| [design/log-ringbuffer.md](design/log-ringbuffer.md) | 로그 링버퍼와 기록 스레드 |
| [design/process-kill.md](design/process-kill.md) | 이전 방식(cgroup을 먼저 고르기)의 설계와 실측: 피해 범위, 지표를 고른 이유, Kubernetes를 뺀 이유 |
| [design/process-target.md](design/process-target.md) | 종료 대상을 프로세스 단위로 고르기: 바꾼 이유, 순위, 내장 보호 명단, 종료 횟수, VM 확인, 한계 |
| [design/protect-name.md](design/protect-name.md) | 프로세스 이름으로 보호하기: 서비스가 아닌 프로그램을 보호하는 `protect_name`, 이름을 고른 이유, 한계 |

## 검증: 어떻게 확인하는가

| 문서 | 내용 |
|---|---|
| [validation/overview.md](validation/overview.md) | 효과 검증 설계: 구성 요소, 조건, 합격 기준, 위험 |
| [validation/measurement.md](validation/measurement.md) | 측정 정의와 규칙 |
| [validation/mlock-control.md](validation/mlock-control.md) | 데몬 `mlockall` 대조군 실험 계획(이슈 #6) |
| [validation/harness.md](validation/harness.md) | 코드 변경 검증 하네스: 단계, 실행 위치, 예외 주입의 약속, VM 판정과 성능 기록 |
| [validation/scan-latency.md](validation/scan-latency.md) | cgroup 수에 따른 스캔 시간 측정과 결과 |

## 환경과 기록

| 문서 | 내용 |
|---|---|
| [lab/environment.md](lab/environment.md) | 실험 환경, VM 플랫폼 선택 경과, 지금까지의 실측 기록(M0, PSI 트리거, 참고용 M1 재현 판정 기록) |
| [reports/related-work.md](reports/related-work.md) | 선행 도구 조사 (작성 시점의 설계 기준) |
| [reports/M4-validation.md](reports/M4-validation.md) | M4 효과 검증 보고서 (본 실행 결과와 한계) |

## 폴더 구성과 문서를 추가할 때

```text
docs/
├── plan.md, roadmap.md   # 무엇을·왜, 순서·진행 상황 (짧게 유지)
├── design/               # 어떻게 만드는가: overview.md가 핵심, 나머지는 주제별 상세 설계
├── validation/           # 어떻게 확인하는가: overview.md가 검증 설계, measurement.md가 측정 규칙
├── lab/                  # 어디서 돌리고 무엇을 쟀는가: 환경과 실측 기록
└── reports/              # 조사와 결과 보고서
```

- 목적이나 범위가 바뀌면 `plan.md`, 순서나 진행 상황은 `roadmap.md`에 적는다.
- 데몬 설계의 핵심은 `design/overview.md`에 쓰고, 주제별 상세 설계는 `design/`에 새 문서로 만들어 이 색인에 추가한다. 설계 결정이 바뀌면 해당 설계 문서에 반영한다.
- 검증 방법과 측정 규칙은 `validation/`, 환경과 실측 값은 `lab/`에 둔다.
- 실험 도구(저장소 루트의 `lab/`, `workload/`, `src/sampler/`)와 측정 원본(`results/`)은 저장소에 없고 로컬에만 있다. 문서가 이 경로를 가리키면 당시 사용한 도구와 원본 위치를 적은 것이다. 보고서에 실린 요약표와 그래프만 `results/`에 둔다.
- 조사나 측정 결과 보고서(예: M4 효과 검증 보고서)는 `reports/`에 둔다.
