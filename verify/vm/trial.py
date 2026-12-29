#!/usr/bin/env python3
"""시험용: GitHub 서버에서 돌린 결과가 예상과 맞는지 보고 표로 모은다. vm-trial.yml이 쓴다.

  trial.py check <기록 폴더> <whole|mixed> <kill|dry>   판정하고 trial.json을 남긴다. 예상과 다르면 1
  trial.py summary <폴더> <계획한 횟수>                 모든 trial.json을 마크다운 표로 출력한다
"""
import glob
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import judge as J  # noqa: E402

KO = {J.PASS: "합격", J.FAIL: "불합격", J.INVALID: "무효"}


def expected(daemon, verdict, metrics):
    """dry는 다른 이유의 불합격과 구분하려고, 1분 넘게 이어진 스래싱을 놓친 경우만 맞다고 본다."""
    if daemon == "kill":
        return verdict == J.PASS
    return verdict == J.FAIL and metrics.get("kill_delay_s") is None and metrics["pressure_s"] * 1000 > J.DEADLINE_MS


def cpu_model():
    try:
        with open("/proc/cpuinfo", encoding="utf-8") as f:
            return re.search(r"model name\s*: (.*)", f.read()).group(1)
    except (OSError, AttributeError):
        return "?"


def check(folder, scenario, daemon):
    verdict, reason, metrics = J.judge(folder, scenario)
    ok = expected(daemon, verdict, metrics)
    with open(os.path.join(folder, "run.json"), encoding="utf-8") as f:
        run = json.load(f)
    with open(os.path.join(folder, "trial.json"), "w", encoding="utf-8") as f:
        json.dump({"scenario": scenario, "daemon": daemon, "expected": ok, "verdict": verdict, "reason": reason,
                   "metrics": metrics, "cpu": cpu_model(), "total_sec": run["total_sec"]}, f, ensure_ascii=False, indent=2)
    print(f"{KO[verdict]}: {reason}" + ("" if ok else "  ← 예상과 다르다"))
    return 0 if ok else 1


def summary(folder, want):
    rows = []
    for d in sorted(glob.glob(os.path.join(folder, "*", ""))):
        name = os.path.basename(os.path.dirname(d))
        found = glob.glob(os.path.join(d, "**", "trial.json"), recursive=True)
        if not found:
            rows.append(f"| {name} | 실행 실패 | 아니요 | | | | | |")
            continue
        with open(found[0], encoding="utf-8") as f:
            t = json.load(f)
        m = t["metrics"]
        cell = lambda k: "" if m.get(k) is None else m[k]
        rows.append(f"| {name} | {KO[t['verdict']]} | {'예' if t['expected'] else '아니요'} | {cell('kill_delay_s')} | "
                    f"{cell('pressure_s')} | {t['total_sec']} | {t['cpu']} | {t['reason']} |")
    good = sum("| 예 |" in r for r in rows)
    print(f"**예상한 판정: 계획한 {want}회 중 {good}회** (기록이 있는 실행 {len(rows)}회)\n")
    print("| 실행 | 판정 | 예상과 같음 | 스래싱 발생 후 종료까지(초) | 스래싱 지속(초) | 전체(초) | 서버 CPU | 이유 |")
    print("|---|---|---|---|---|---|---|---|")
    print("\n".join(rows))
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    if len(sys.argv) == 5 and sys.argv[1] == "check":
        sys.exit(check(*sys.argv[2:]))
    if len(sys.argv) == 4 and sys.argv[1] == "summary":
        sys.exit(summary(*sys.argv[2:]))
    print(__doc__, file=sys.stderr)
    sys.exit(2)
