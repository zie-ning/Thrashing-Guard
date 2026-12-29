#!/usr/bin/env python3
"""시나리오를 돌려 판정하고, 필요하면 다시 돌려 비교하고, 기록과 PR 댓글을 만든다. verify.sh가 부른다.

- 무효면 그 시나리오를 한 번만 다시 돌린다.
- 불합격이면 PR 코드를 한 번 더, main 코드를 한 번 돌려 비교한다. 다시 합격해도 불합격은 불합격이다.
- 모든 실행을 history.jsonl에 한 줄씩 남긴다.

종료 코드는 judge.py와 같다(합격 0, 불합격 10, 무효 20).
"""
import argparse
import hashlib
import json
import os
import subprocess
import sys

import judge as J

HERE = os.path.dirname(os.path.abspath(__file__))
SCENARIOS = ("whole", "mixed")
KO = {J.PASS: "합격", J.FAIL: "불합격", J.INVALID: "무효"}
RANGE_MIN, RANGE_LAST = 5, 20  # 지난 합격이 5회 이상이면 최근 20회의 범위를 보여 준다


def tool_version():
    """검증 도구의 지문. 부하나 판정 기준이 바뀌기 전의 기록과 섞어 비교하지 않기 위한 것이다."""
    h = hashlib.sha256()
    for name in ("run.sh", "judge.py", "psirec.c", "load.c"):
        with open(os.path.join(HERE, name), "rb") as f:
            h.update(f.read())
    return h.hexdigest()[:12]


def run_vm(commit, scenario, folder):
    """run.sh로 한 번 돌린다. 끝까지 돌지 못했으면 False."""
    return subprocess.run(["bash", os.path.join(HERE, "run.sh"), scenario, "--ref", commit, "--out", folder],
                          stdout=sys.stderr).returncode == 0


class Session:
    def __init__(self, pr, head, base, out, history, run=run_vm):
        self.pr, self.commits = pr, {"pr": head, "main": base}
        self.out, self.history, self.run = out, history, run
        self.tool = tool_version()
        self.count = 0

    def once(self, side, scenario):
        """한 번 돌려 판정하고 history.jsonl에 남긴다."""
        self.count += 1
        name = f"{self.count}-{scenario}-{side}"
        folder = os.path.join(self.out, name)
        if self.run(self.commits[side], scenario, folder):
            verdict, reason, metrics = J.judge(folder, scenario)
        else:
            verdict, reason, metrics = J.INVALID, "VM 실행을 끝내지 못했다", {}
        info = {}
        try:
            with open(os.path.join(folder, "run.json"), encoding="utf-8") as f:
                info = json.load(f)
        except (OSError, ValueError):
            pass
        rec = {"time": info.get("time"), "pr": self.pr, "side": side, "commit": self.commits[side],
               "scenario": scenario, "verdict": verdict, "reason": reason, "metrics": metrics,
               "vm": info.get("vm"), "hog_mib": info.get("hog_mib"), "total_sec": info.get("total_sec"),
               "tool": self.tool, "record": f"{os.path.basename(self.out)}/{name}"}
        with open(self.history, "a", encoding="utf-8") as f:
            f.write(json.dumps(rec, ensure_ascii=False) + "\n")
        print(f"[{scenario}, {side}] {KO[verdict]}: {reason}", file=sys.stderr)
        return rec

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


def past_passes(history, scenario, tool):
    """같은 도구로 얻은 지난 합격 기록의 수치. 이번 실행을 더하기 전에 읽는다."""
    out = []
    try:
        with open(history, encoding="utf-8") as f:
            for line in f:
                try:
                    r = json.loads(line)
                except ValueError:
                    continue
                if r.get("verdict") == J.PASS and r.get("scenario") == scenario and r.get("tool") == tool:
                    out.append(r["metrics"])
    except FileNotFoundError:
        pass
    return out[-RANGE_LAST:]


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


def range_cell(past, keys, scale, digits, unit):
    values = []
    for k in keys:
        got = [m[k] for m in past if m.get(k) is not None]
        lo, hi = (num(min(got), scale, digits), num(max(got), scale, digits)) if got else ("-", "-")
        values.append(lo if lo == hi else f"{lo}~{hi}")
    return "-" if set(values) == {"-"} else " / ".join(values) + unit


def comment(head, results, past):
    """results: {시나리오: (대표 실행, 모든 실행, 결론)}, past: {시나리오: 지난 합격 수치 목록}"""
    verdict = overall([r[0]["verdict"] for r in results.values()])
    extra = sum(len(r[1]) for r in results.values()) - len(results)
    out = [f"**VM 검증: {KO[verdict]}** (커밋 `{head[:7]}`, 추가 실행 {extra}회)", ""]
    for name, (main, runs, conclusion) in results.items():
        if len(runs) == 1:
            continue
        out.append(f"- `{name}`: {main['reason']}." + (f" {conclusion}" if conclusion else ""))
        for r in runs:
            out.append(f"  - {'PR' if r['side'] == 'pr' else '`main`'} `{r['commit'][:7]}`: {KO[r['verdict']]}, {r['reason']}")
    if out[-1]:
        out.append("")

    head_cells, rows = [""], [["판정"]] + [[r[0]] for r in ROWS]
    for name, (main, _, _) in results.items():
        head_cells.append(f"`{name}`")
        rows[0].append(KO[main["verdict"]])
        for row, spec in zip(rows[1:], ROWS):
            row.append(cell(main["metrics"], *spec[1:]))
        if len(past[name]) >= RANGE_MIN:
            head_cells.append(f"지난 합격 {len(past[name])}회")
            rows[0].append("")
            for row, spec in zip(rows[1:], ROWS):
                row.append(range_cell(past[name], *spec[1:]))
    out += ["| " + " | ".join(head_cells) + " |", "|" + "---|" * len(head_cells)]
    out += ["| " + " | ".join(r) + " |" for r in rows]
    out += ["", "스래싱 발생은 데몬의 종료 조건이 처음 성립한 때입니다. page fault는 데몬이 측정하는 동안 겪은 횟수입니다. "
            "CPU는 코어 하나를 100%로 본 평균입니다. 정상 데몬은 몇 초 안에 종료하므로 스래싱 구간의 값은 실행마다 달라질 수 있습니다."]
    return "\n".join(out) + "\n"


def verify(session, head):
    past = {s: past_passes(session.history, s, session.tool) for s in SCENARIOS}
    results = {s: session.scenario(s) for s in SCENARIOS}
    with open(os.path.join(session.out, "comment.md"), "w", encoding="utf-8", newline="\n") as f:
        f.write(comment(head, results, past))
    return overall([r[0]["verdict"] for r in results.values()])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pr", type=int, required=True)
    for name in ("--head", "--base", "--out", "--history"):
        ap.add_argument(name, required=True)
    a = ap.parse_args()
    return J.EXIT[verify(Session(a.pr, a.head, a.base, a.out, a.history), a.head)]


if __name__ == "__main__":
    sys.exit(main())
