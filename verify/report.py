#!/usr/bin/env python3
"""시나리오를 돌려 판정하고, 필요하면 다시 돌려 비교하고, PR 댓글을 만든다. CI가 부른다.

  report.py run --scenario single|group --new 커밋 --base 커밋 --out 폴더
      VM에서 돌려 판정하고 <폴더>/result.json을 남긴다. 종료 코드는 judge.py와 같다(합격 0, 불합격 10, 무효 20).
  report.py comment --head 커밋 폴더...
      각 폴더의 result.json을 모아 댓글을 표준 출력에 쓴다.

- 무효면 그 시나리오를 한 번만 다시 돌린다.
- 불합격이면 PR 코드를 한 번 더, main 코드를 한 번 돌려 비교한다. 다시 합격해도 불합격은 불합격이다.
"""
import argparse
import json
import os
import subprocess
import sys

import judge as J

HERE = os.path.dirname(os.path.abspath(__file__))
SCENARIOS = ("single", "group")
TITLE = {"single": "프로세스 종료", "group": "cgroup 종료"}  # 댓글에 쓰는 이름
KO = {J.PASS: "합격", J.FAIL: "불합격", J.INVALID: "무효"}


def run_vm(commit, scenario, folder):
    """run.sh로 한 번 돌린다. 끝까지 돌지 못했으면 False."""
    return subprocess.run(["bash", os.path.join(HERE, "run.sh"), scenario, "--ref", commit, "--out", folder],
                          stdout=sys.stderr).returncode == 0


class Session:
    def __init__(self, new, base, out, run=run_vm):
        self.commits, self.out, self.run = {"pr": new, "main": base}, out, run
        self.count = 0

    def once(self, side, scenario):
        """한 번 돌려 판정한다."""
        self.count += 1
        folder = os.path.join(self.out, f"{self.count}-{side}")
        if self.run(self.commits[side], scenario, folder):
            verdict, reason, metrics = J.judge(folder, scenario)
        else:
            verdict, reason, metrics = J.INVALID, "VM 실행을 끝내지 못했다", {}
        print(f"[{scenario}, {side}] {KO[verdict]}: {reason}", file=sys.stderr)
        return {"side": side, "commit": self.commits[side], "verdict": verdict, "reason": reason, "metrics": metrics}

    def scenario(self, name):
        """(대표 실행, 모든 실행, 비교 결론)을 돌려준다."""
        runs = [self.once("pr", name)]
        if runs[-1]["verdict"] == J.INVALID:
            runs.append(self.once("pr", name))
        main = runs[-1]
        if main["verdict"] != J.FAIL:
            return main, runs, None
        again, base = self.once("pr", name), self.once("main", name)
        return main, runs + [again, base], conclude(again["verdict"], base["verdict"])


def conclude(again, base):
    if again == J.FAIL and base == J.PASS:
        return "다시 돌려도 불합격이고 `main`은 합격입니다. 이 PR 때문일 가능성이 높습니다."
    if again == J.FAIL and base == J.FAIL:
        return "`main`도 불합격입니다. 이 PR 전부터 있던 문제로 보입니다."
    if again == J.PASS:
        return "다시 돌리니 합격했습니다. 가끔 생기는 문제로 보입니다."
    return "비교 실행이 무효라 원인을 가리지 못했습니다."


def overall(verdicts):
    return next((v for v in (J.FAIL, J.INVALID) if v in verdicts), J.PASS)


def num(v, scale=1.0, digits=0):
    return "-" if v is None else f"{v * scale:.{digits}f}"


# 이름, 수치, 배율, 소수 자릿수, 단위
ROWS = (
    ("스래싱 발생 후 원인 종료까지 걸린 시간", ("kill_delay_s",), 1, 1, "초"),
    ("메모리(유휴 / 스래싱 / 종료 후)", ("rss_idle_kb", "rss_thrash_kb", "rss_after_kb"), 1, 0, " kB"),
    ("CPU(유휴 / 스래싱 / 종료 후)", ("cpu_idle_pct", "cpu_thrash_pct", "cpu_after_pct"), 1, 3, "%"),
    ("가장 긴 스캔", ("max_scan_us",), 0.001, 2, " ms"),
    ("가장 긴 루프 지연", ("max_delay_ms",), 1, 0, " ms"),
    ("page fault 발생 횟수", ("page_faults",), 1, 0, "회"),
)


def cell(metrics, keys, scale, digits, unit):
    values = [num(metrics.get(k), scale, digits) for k in keys]
    return "-" if set(values) == {"-"} else " / ".join(values) + unit


def comment(head, results):
    """results: {시나리오: (대표 실행, 모든 실행, 결론)}"""
    verdict = overall([r[0]["verdict"] for r in results.values()])
    extra = sum(len(r[1]) for r in results.values()) - len(results)
    out = [f"**VM 검증: {KO[verdict]}** (커밋 `{head[:7]}`, 추가 실행 {extra}회)", ""]
    for name, (main, runs, conclusion) in results.items():
        if main["verdict"] == J.PASS and len(runs) == 1:
            continue
        out.append(f"- {TITLE[name]}: {main['reason']}." + (f" {conclusion}" if conclusion else ""))
        for r in runs:
            out.append(f"  - {'PR' if r['side'] == 'pr' else f"`main` `{r['commit'][:7]}`"}: {KO[r['verdict']]}, {r['reason']}")
    if out[-1]:
        out.append("")

    head_cells, rows = [""], [["판정"]] + [[r[0]] for r in ROWS]
    for name, (main, _, _) in results.items():
        head_cells.append(TITLE[name])
        rows[0].append(KO[main["verdict"]])
        for row, spec in zip(rows[1:], ROWS):
            row.append(cell(main["metrics"], *spec[1:]))
    out += ["| " + " | ".join(head_cells) + " |", "|" + "---|" * len(head_cells)]
    out += ["| " + " | ".join(r) + " |" for r in rows]
    out += ["", "스래싱 발생은 데몬의 종료 조건이 처음 성립한 때입니다. page fault는 데몬이 측정하는 동안 겪은 횟수입니다. "
            "CPU는 코어 하나를 100%로 본 평균입니다. 스래싱 구간은 짧아 값이 실행마다 달라질 수 있습니다."]
    return "\n".join(out) + "\n"


def load(folders):
    """작업이 도중에 죽어 결과가 없는 시나리오는 무효로 적는다."""
    results = {}
    for name in SCENARIOS:
        lost = {"side": "pr", "commit": "", "verdict": J.INVALID, "reason": "결과가 남지 않았다", "metrics": {}}
        results[name] = (lost, [lost], None)
    for folder in folders:
        try:
            with open(os.path.join(folder, "result.json"), encoding="utf-8") as f:
                r = json.load(f)
        except OSError:
            continue
        results[r["scenario"]] = (r["main"], r["runs"], r["conclusion"])
    return results


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("run")
    p.add_argument("--scenario", required=True, choices=SCENARIOS)
    for name in ("--new", "--base", "--out"):
        p.add_argument(name, required=True)
    p = sub.add_parser("comment")
    p.add_argument("--head", required=True)
    p.add_argument("folders", nargs="*")
    a = ap.parse_args()
    sys.stdout.reconfigure(encoding="utf-8")
    if a.cmd == "comment":
        sys.stdout.write(comment(a.head, load(a.folders)))
        return 0
    os.makedirs(a.out, exist_ok=True)
    rep, runs, conclusion = Session(a.new, a.base, a.out).scenario(a.scenario)
    with open(os.path.join(a.out, "result.json"), "w", encoding="utf-8") as f:
        json.dump({"scenario": a.scenario, "main": rep, "runs": runs, "conclusion": conclusion}, f, ensure_ascii=False, indent=2)
    return J.EXIT[rep["verdict"]]


if __name__ == "__main__":
    sys.exit(main())
