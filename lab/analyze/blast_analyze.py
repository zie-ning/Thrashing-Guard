#!/usr/bin/env python3
"""피해 범위 실험 1회의 결과를 계산한다 (lab/blast/run.sh의 출력 디렉터리).

VM 밖 시계와 VM 시계를 서로 맞추지 않는다. WSL 시계가 실행 중 수 초씩 빨라졌다가 되돌려져서
(본 실행에서 두 시계를 맞춘 종료 시각이 요청이 멈춘 시각보다 앞서는 일이 있었다) 맞춘 값을 믿을 수 없기 때문이다.
그래서 지표를 두 묶음으로 나누고, 각 묶음은 한 시계 안에서만 계산한다.

VM 밖(부하 생성기 기록, requests.tsv)
  정상 응답      성공했고 1초 안에 끝난 요청(평소 약 0.22초)
  요청 멈춤      기준 구간 뒤 처음으로 정상이 아닌(실패했거나 1초 넘게 걸린) 요청의 시작
  불능 시간      기준 구간 뒤를 요청 시작 시각으로 1초 칸으로 나눴을 때, 정상 응답이 절반 미만인 칸의 수(초).
                구간의 시작·끝을 찾지 않고 나쁜 초만 센다. 앞의 정의(요청 멈춤 뒤 처음 5연속 정상까지)는
                스래싱 초반의 느린 요청 하나에 걸려 0.1초로 무너지거나, 늦게 섞인 느린 응답에 늘어나서 바꿨다.
  복구          마지막 나쁜 칸이 끝난 뒤의 첫 정상 응답
  실패 / 느린 성공  요청 멈춤 이후 실패한 요청 수 / 성공했지만 1초 이상 걸린 요청 수
  살아남은 워커  요청 멈춤 전에 응답한 워커 식별자 중 복구 뒤에도 응답한 것의 수

VM 안(데몬 로그, Docker 이벤트, 감시기 기록)
  결정          데몬의 첫 `judge kill`(cgroup 모드는 실제 종료, worker 모드는 dry-run 결정)
  die − 결정     cgroup 모드: 결정부터 Docker가 컨테이너 종료(die)를 알아챌 때까지
  종료 − 결정    worker 모드: 결정부터 감시기가 원인 워커를 죽일 때까지

사용법: blast_analyze.py <결과 디렉터리> [--text]
"""

import argparse
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m4_analyze import parse_daemon_log  # noqa: E402

NORMAL_LATENCY_NS = 1_000_000_000  # 평소 응답은 약 0.22초


def _read(path):
    if not os.path.exists(path):
        return None
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def load_requests(path):
    rows = []
    for line in (_read(path) or "").splitlines()[1:]:
        p = line.split("\t")
        if len(p) < 4:
            continue
        rows.append({"start": int(p[1]), "end": int(p[2]), "outcome": p[3], "detail": p[4] if len(p) > 4 else ""})
    rows.sort(key=lambda r: r["start"])
    return rows


def is_normal(r):
    """정상 응답: 성공했고 1초 안에 끝남. 스래싱 중 붙잡혀 있다가 늦게 성공한 요청은 정상으로 치지 않는다."""
    return r["outcome"] == "ok" and r["end"] - r["start"] < NORMAL_LATENCY_NS


def parse_oracle(text):
    """감시기 결과 한 줄(kill_unix_ns=… pid=… rc=…)을 읽는다."""
    for line in (text or "").splitlines():
        if line.startswith("kill_unix_ns="):
            kv = dict(p.split("=", 1) for p in line.split() if "=" in p)
            return {"kill_unix_ns": int(kv["kill_unix_ns"]), "pid": int(kv["pid"]), "rc": int(kv["rc"])}
    return None


def load_docker_events(path):
    """docker events 출력(`<TimeNano> <Action>`)을 VM 시계 그대로 (시각, 동작) 목록으로 읽는다."""
    out = []
    for line in (_read(path) or "").splitlines():
        p = line.split()
        if len(p) == 2 and p[0].isdigit():
            out.append((int(p[0]), p[1]))
    return out


def client_side(reqs, baseline_sec):
    """VM 밖 지표. 부하 생성기 한 시계 안에서만 계산한다."""
    if not reqs:
        return {"status": "no_requests"}
    begin = reqs[0]["start"] + baseline_sec * 1_000_000_000
    i0 = next((i for i, r in enumerate(reqs) if r["start"] >= begin and not is_normal(r)), None)
    before = reqs[:i0] if i0 is not None else reqs
    tags_before = {r["detail"] for r in before if r["outcome"] == "ok"}
    if i0 is None:
        return {"status": "no_stall", "requests": len(reqs)}
    # 요청 시작 시각으로 1초 칸을 나눈다. 부하 생성기는 정해진 시각마다 요청을 보내므로 멈춘 동안에도 칸이 빈다.
    slots = {}
    for r in reqs:
        if r["start"] < begin:
            continue
        k = (r["start"] - reqs[0]["start"]) // 1_000_000_000
        n, ok = slots.get(k, (0, 0))
        slots[k] = (n + 1, ok + is_normal(r))
    bad_slots = sorted(k for k, (n, ok) in slots.items() if ok * 2 < n)
    # 복구: 마지막 나쁜 칸이 끝난 뒤. 그 뒤로 정상 응답이 하나도 없으면 복구하지 못한 것으로 본다.
    rec_ns = reqs[0]["start"] + ((bad_slots[-1] + 1) * 1_000_000_000 if bad_slots else 0)
    rec_i = next((j for j in range(i0, len(reqs)) if reqs[j]["start"] >= rec_ns and is_normal(reqs[j])), None)
    after = reqs[i0:]
    ok_after = [r for r in after if r["outcome"] == "ok"]
    res = {
        "status": "recovered" if rec_i is not None else "not_recovered",
        "requests": len(reqs),
        "unavailable_s": len(bad_slots),
        "failed": sum(1 for r in after if r["outcome"] != "ok"),
        "failed_by_outcome": {},
        "slow_ok": sum(1 for r in ok_after if not is_normal(r)),
        "max_ok_latency_s": round(max((r["end"] - r["start"] for r in ok_after), default=0) / 1e9, 1),
        "workers_before": len(tags_before),
    }
    for r in after:
        if r["outcome"] != "ok":
            res["failed_by_outcome"][r["outcome"]] = res["failed_by_outcome"].get(r["outcome"], 0) + 1
    if rec_i is not None:
        tags_after = {r["detail"] for r in reqs[rec_i:] if r["outcome"] == "ok"}
        res["workers_survived"] = len(tags_before & tags_after)
    return res


_KV_RE = re.compile(r"(\w+)=(\S+)")


def kill_lines(text):
    """데몬 로그의 `judge kill` 줄마다 key=value 전부(scope, why, pid, share_x100, pick_us 등)를 순서대로 돌려준다."""
    out = []
    for line in (text or "").splitlines():
        i = line.find("judge kill")
        if i >= 0:
            out.append(dict(_KV_RE.findall(line[i:])))
    return out


def culprit_pid(d):
    """하네스가 무거운 요청 20초 뒤 기록한 원인 워커(RSS가 가장 큰 워커). 없으면 None."""
    m = re.search(r"culprit=(\d+)", _read(os.path.join(d, "culprit.txt")) or "")
    return int(m.group(1)) if m else None


def daemon_choice(d):
    """데몬의 첫 종료 결정과 그 뒤 결정들(프로세스 단위 종료 검증용)."""
    lines = kill_lines(_read(os.path.join(d, "daemon.log")))
    if not lines:
        return {}
    first = lines[0]
    res = {
        "first_scope": first.get("scope"),
        "first_why": first.get("why"),
        "first_pid": int(first["pid"]) if "pid" in first else None,
        "first_share_x100": int(first["share_x100"]) if "share_x100" in first else None,
        "first_nproc": int(first["nproc"]) if "nproc" in first else None,
        "pick_us": [int(k["pick_us"]) for k in lines if "pick_us" in k],
        "scopes": [f"{k.get('scope')}/{k.get('why', '-')}" for k in lines],
    }
    cp = culprit_pid(d)
    res["culprit_pid"] = cp
    res["pid_match"] = None if cp is None or res["first_pid"] is None else res["first_pid"] == cp
    return res


def vm_side(d, mode):
    """VM 안 지표. VM 시계 안에서만 계산한다."""
    dlog = parse_daemon_log(_read(os.path.join(d, "daemon.log")), 0)
    want_dry = mode == "worker"
    decisions = [k for k in dlog["kills"] if k["dry_run"] == want_dry]
    res = {"decisions": len(decisions), "cands": [k["cand"] for k in decisions]}
    res.update(daemon_choice(d))
    if not decisions:
        return res
    t_dec = decisions[0]["t_ns"]
    if mode in ("cgroup", "process"):
        ev = load_docker_events(os.path.join(d, "docker_events.txt"))
        die = next((t for t, a in ev if a == "die" and t >= t_dec), None)
        start = next((t for t, a in ev if a == "start" and die is not None and t >= die), None)
        res["die_after_decision_s"] = None if die is None else round((die - t_dec) / 1e9, 1)
        res["restart_after_decision_s"] = None if start is None else round((start - t_dec) / 1e9, 1)
    else:
        oracle = parse_oracle(_read(os.path.join(d, "oracle.txt")))
        res["oracle"] = oracle
        if oracle and oracle["rc"] == 0:
            res["kill_after_decision_s"] = round((oracle["kill_unix_ns"] - t_dec) / 1e9, 2)
    return res


def evaluate(d):
    run = json.loads(_read(os.path.join(d, "run.json")) or "{}")
    if not run:
        return {"status": "no_run_json"}
    mode = run.get("mode", "cgroup")
    res = {"mode": mode,
           "client": client_side(load_requests(os.path.join(d, "requests.tsv")), run.get("baseline_sec", 20)),
           "vm": vm_side(d, mode)}
    exp = (_read(os.path.join(d, "export.tsv")) or "").splitlines()
    if len(exp) > 1:
        p = exp[1].split("\t")
        res["export_curl_rc"] = int(p[2])
    state = _read(os.path.join(d, "app_state.txt"))
    if state:
        res["app_state"] = state.strip()
    dm = _read(os.path.join(d, "dmesg_oom.txt"))
    res["kernel_oom_kills"] = None if dm is None else sum(1 for line in dm.splitlines() if "Killed process" in line)
    return res


def text_summary(res):
    c, v = res.get("client", {}), res.get("vm", {})
    if c.get("status") not in ("recovered", "not_recovered"):
        return f"요청 멈춤 없음 또는 기록 없음: {c}"
    lines = [
        f"[{res['mode']}] 불능 시간 {c['unavailable_s']}초 ({c['status']}), 실패 {c['failed']}개 {c['failed_by_outcome']}, "
        f"느린 성공 {c['slow_ok']}개(최대 {c['max_ok_latency_s']}초), 살아남은 워커 {c.get('workers_survived')}/{c['workers_before']}",
        f"VM 안: 결정 {v.get('decisions')}회, Docker die {v.get('die_after_decision_s')}초 뒤, "
        f"재시작 {v.get('restart_after_decision_s')}초 뒤, 감시기 종료 {v.get('kill_after_decision_s')}초 뒤",
        f"무거운 요청 curl_rc={res.get('export_curl_rc')}, 컨테이너 {res.get('app_state')}, 커널 OOM 종료 {res.get('kernel_oom_kills')}건",
    ]
    if v.get("first_scope"):
        lines.append(
            f"데몬 결정: {v.get('scopes')}, 고른 PID {v.get('first_pid')}(몫 {v.get('first_share_x100')}/10000, "
            f"프로세스 {v.get('first_nproc')}개) / 원인 워커 {v.get('culprit_pid')} -> 일치 {v.get('pid_match')}, "
            f"읽기 시간 {v.get('pick_us')} us")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("dir")
    ap.add_argument("--text", action="store_true", help="사람이 읽는 요약을 출력한다")
    args = ap.parse_args()
    res = evaluate(args.dir)
    if args.text:
        print(text_summary(res))
    else:
        json.dump(res, sys.stdout, ensure_ascii=False, indent=2)
        print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
