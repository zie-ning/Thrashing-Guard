#!/usr/bin/env python3
"""VM 검사 1회의 기록을 읽어 합격, 불합격, 무효를 판정한다. VM은 필요 없다.

기준과 이유는 docs/validation/harness.md 4절에 있다. 여기를 바꾸면 문서도 함께 바꾼다.

사용법: judge.py <기록 폴더> --scenario single|group [--mem-total-kb N]

입력(기록 폴더 안):
  setup.txt  시작할 때의 프로세스("proc <cgroup> <pid> <이름> adj=<n> ppid=<n>")와 "MemTotal: <n> kB"
  psi.tsv    psirec의 1초 기록. 데몬과 별개로 잰 값이라 종료 조건을 다시 계산하는 데 쓴다
  tg.log     데몬 로그
  end.txt    끝날 때 살아 있는 프로세스("끝 <cgroup>: <pid>(<이름>) ..."), 데몬 상태, 커널 OOM 기록

출력: 판정, 이유, 수치를 담은 JSON 한 개. 종료 코드는 합격 0, 불합격 10, 무효 20이다.
스크립트 자체의 오류(파이썬은 1, 사용법은 2)와 섞이지 않게 떨어뜨려 두었다.
"""
import argparse
import json
import os
import re
import sys
from datetime import datetime

PASS, FAIL, INVALID = "pass", "fail", "invalid"
EXIT = {PASS: 0, FAIL: 10, INVALID: 20}

# 데몬의 기본 설정과 같은 종료 조건. 데몬 코드를 가져다 쓰지 않는다(데몬의 계산이 틀리면 판정도 같이 틀린다)
WINDOW_MS = 10_000
MEM_FULL, MEM_AVAIL = 0.10, 0.10
IO_FULL, IO_AVAIL = 0.50, 0.05

DEADLINE_MS = 60_000     # 조건이 성립한 뒤 이 안에 종료해야 한다
EPISODE_GAP_MS = 10_000  # 조건이 이보다 짧게 끊기면 같은 스래싱으로 본다
KILL_SLACK_MS = 5_000    # 종료 시각과 조건 성립 시각을 맞춰 볼 때의 여유(1초 기록, 로그가 써지는 시각의 차이)
SETTLE_MS = 30_000       # 종료 뒤 이 시간이 지나면 압력이 풀려 있어야 한다
MAX_GAP_MS = 5_000       # psirec 기록이 이보다 오래 끊기면 판정하지 않는다
MAX_RSS_KB = 2048
MAX_SCAN_US = 1_000_000

HOG, OTHERS = "docker-hog.scope", ("app", "guard")  # HOG는 후보가 cgroup이던 옛 로그에만 나온다


class Undecidable(Exception):
    """기록이 모자라 판정할 수 없다."""


def read(folder, name):
    try:
        with open(os.path.join(folder, name), encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError as e:
        raise Undecidable(f"{name}을 읽을 수 없다") from e


def load_psi(text):
    rows = []
    for line in text.splitlines():
        v = line.split()
        if len(v) >= 14 and all(x.isdigit() for x in v):  # 쓰는 도중 잘린 줄은 버린다
            v = [int(x) for x in v]
            rows.append({"ms": v[0], "full": v[2], "io": v[4], "avail": v[7], "minflt": v[10], "majflt": v[11], "rss": v[12],
                         "cpu": v[14] if len(v) > 14 else None})
    if len(rows) < 2:
        raise Undecidable("psi.tsv에 기록이 없다")
    gap = max(b["ms"] - a["ms"] for a, b in zip(rows, rows[1:]))
    if gap > MAX_GAP_MS:
        raise Undecidable(f"psi.tsv가 {gap / 1000:.1f}초 끊겼다")
    return rows


def windows(rows, mem_total_kb):
    """최근 10초 평균 압력과 종료 조건의 성립 여부를 1초마다 계산한다.

    데몬은 0.25초마다 보므로 조건이 성립하고 종료로 메모리가 풀리는 일이 1초 기록 사이에 다 끝날 수 있다.
    그래서 조건은 직전 기록과 이번 기록 사이에 성립할 수 있었는지로 본다(압력은 큰 쪽, 가용 메모리는 작은 쪽).
    """
    out, j, prev = [], 0, None
    for r in rows:
        while j + 1 < len(rows) and rows[j + 1]["ms"] <= r["ms"] - WINDOW_MS:
            j += 1
        p = rows[j]
        dt_us = (r["ms"] - p["ms"]) * 1000
        if dt_us < WINDOW_MS * 1000:
            continue
        full, io = (r["full"] - p["full"]) / dt_us, (r["io"] - p["io"]) / dt_us
        avail = r["avail"] / mem_total_kb
        pf, pi, pa = prev or (full, io, avail)
        prev = (full, io, avail)
        low = min(avail, pa)
        out.append({"ms": r["ms"], "full": full,
                    "cond": (max(full, pf) >= MEM_FULL and low <= MEM_AVAIL) or
                            (max(io, pi) >= IO_FULL and low <= IO_AVAIL)})
    return out


def episodes(win):
    """종료 조건이 이어진 구간 [시작, 끝]의 목록."""
    eps = []
    for w in win:
        if not w["cond"]:
            continue
        if eps and w["ms"] - eps[-1][1] <= EPISODE_GAP_MS:
            eps[-1][1] = w["ms"]
        else:
            eps.append([w["ms"], w["ms"]])
    return eps


def fields(line):
    return dict(re.findall(r"(\w+)=(\S+)", line))


def log_ms(line):
    return int(datetime.fromisoformat(line.split()[0].replace("Z", "+00:00")).timestamp() * 1000)


def load_procs(setup, scenario):
    """시나리오가 심어 둔 원인의 PID, 살아 있어야 하는 PID, 원인과 함께 종료돼야 하는 PID를 돌려준다."""
    procs = [(c, int(pid), name, int(adj), int(ppid)) for c, pid, name, adj, ppid in
             re.findall(r"^proc (\w+) (\d+) (\S+) +adj=(-?\d+) ppid=(\d+)", setup, re.M)]
    culprit = [p[1] for p in procs if p[0] == "hog" and p[2] == "tg-load"]
    keep = {p[1]: p[0] for p in procs if p[0] in OTHERS}
    mates = [p[1] for p in procs if p[0] == "hog" and p[1] not in culprit] if scenario == "group" else []
    if scenario == "single":
        # 원인을 띄운 보호된 메인. 메인이 1000초마다 새로 띄우는 sleep은 보지 않는다
        keep.update({p[1]: "hog의 메인" for p in procs if p[0] == "hog" and p[3] == -1000 and p[4] == 1})
    want = len(OTHERS) + (scenario == "single")
    if len(culprit) != 1 or len(keep) != want or (scenario == "group" and not mates):
        raise Undecidable("setup.txt에서 원인, 살아 있어야 할 프로세스, 함께 종료돼야 할 프로세스를 찾지 못했다")
    return culprit[0], keep, mates


def judge(folder, scenario, mem_total_kb=None):
    """(판정, 이유, 수치)를 돌려준다."""
    m = {}
    try:
        return (*decide(folder, scenario, mem_total_kb, m), m)
    except Undecidable as e:
        return INVALID, str(e), m


def decide(folder, scenario, mem_total_kb, m):
    setup, log, end = (read(folder, n) for n in ("setup.txt", "tg.log", "end.txt"))
    rows = load_psi(read(folder, "psi.tsv"))
    if mem_total_kb is None:
        found = re.search(r"^MemTotal: +(\d+) kB", setup, re.M)
        if not found:
            raise Undecidable("setup.txt에 MemTotal이 없다")
        mem_total_kb = int(found.group(1))
    culprit, keep, mates = load_procs(setup, scenario)

    lines = log.splitlines()
    alive = {int(p) for l in re.findall(r"^끝 \w+:(.*)$", end, re.M) for p in re.findall(r"(\d+)\(", l)}
    oom = {int(p) for p in re.findall(r"Out of memory: Killed process (\d+)", end)}
    state = re.search(r"^데몬 (\S+) 재시작 (\d+)", end, re.M)
    if len(re.findall(r"^끝 \w+:", end, re.M)) != 3 or not state:
        raise Undecidable("end.txt에 생존 여부나 데몬 상태가 없다")
    kills = [(log_ms(l), fields(l)) for l in lines if " judge kill " in l]
    kills = [(t, f) for t, f in kills if f.get("dry_run") == "0" and f.get("result") == "0"]
    win = windows(rows, mem_total_kb)
    eps = episodes(win)
    measure(m, rows, lines, eps, kills)

    # 1. 데몬이 죽었나
    if state.group(1) != "active" or state.group(2) != "0":
        return FAIL, f"데몬이 끝까지 살아 있지 않았다(상태 {state.group(1)}, 재시작 {state.group(2)}회)"

    # 2. 원인이 아닌 것을 종료했나. 로그와 실제 생존 여부를 모두 본다
    for _, f in kills:
        # 지금 로그는 cand가 프로세스 이름이고 unit이 있다. 옛 로그(main과 비교할 때)는 cand가 cgroup 이름이다
        hit = f.get("pid") == str(culprit) if "unit" in f else f.get("cand") == HOG
        if not hit:
            return FAIL, f"원인이 아닌 {f.get('cand')}({f.get('pid', '-')})을 종료했다"
        if scenario == "group" and "unit" in f and f.get("scope") != "group":
            return FAIL, f"묶인 cgroup을 통째로 종료하지 않았다(scope={f.get('scope')}, why={f.get('why', '-')})"
    for pid, who in keep.items():
        if pid not in alive and pid not in oom:
            return FAIL, f"원인이 아닌 {who}({pid})이 사라졌다"

    # 3. 조건이 성립하지 않았는데 종료했나
    for t, _ in kills:
        if not any(w["cond"] and t - KILL_SLACK_MS <= w["ms"] <= t + KILL_SLACK_MS for w in win):
            return FAIL, "종료 조건이 성립하지 않았는데 종료했다"

    # 4. 조건이 성립한 뒤 1분 안에 원인을 종료했나
    first = kills[0][0] if kills else None
    for a, b in eps:
        stop = b if first is None or first > b + KILL_SLACK_MS else first
        if stop - a > DEADLINE_MS:
            return FAIL, f"종료 조건이 {(stop - a) / 1000:.0f}초 이어지는 동안 원인을 종료하지 않았다"
    if oom:
        return INVALID, f"1분이 되기 전에 커널 OOM killer가 종료했다(PID {', '.join(map(str, sorted(oom)))})"
    if first is None:
        return INVALID, "스래싱이 1분 이어지지 않아 데몬이 종료해야 하는 상황이 아니었다"
    if culprit in alive:
        return FAIL, f"종료했다고 기록했지만 원인({culprit})이 살아 있다"
    left = [p for p in mates if p in alive]
    if left:
        return FAIL, f"묶음에서 함께 종료돼야 할 프로세스({', '.join(map(str, left))})가 살아 있다"

    # 5. 압력이 풀렸나, 합격선을 지켰나
    after = [w for w in win if w["ms"] >= kills[-1][0] + SETTLE_MS]
    if not after:
        raise Undecidable("종료 뒤의 기록이 30초보다 짧다")
    if any(w["full"] >= MEM_FULL for w in after):
        return FAIL, "종료하고 30초가 지나도 압력이 풀리지 않았다"
    if m["rss_idle_kb"] is None or m["max_scan_us"] is None:
        raise Undecidable("유휴 메모리나 스캔 시간 기록이 없다")
    if m["rss_idle_kb"] > MAX_RSS_KB:
        return FAIL, f"유휴 VmRSS {m['rss_idle_kb']} kB가 {MAX_RSS_KB} kB를 넘었다"
    if m["max_scan_us"] >= MAX_SCAN_US:
        return FAIL, f"가장 오래 걸린 스캔 {m['max_scan_us'] / 1e6:.2f}초가 1초를 넘었다"
    return PASS, f"종료 조건이 성립하고 {m['kill_delay_s']}초 뒤에 {'묶음만' if scenario == 'group' else '원인만'} 종료했다"


def measure(m, rows, lines, eps, kills):
    """합격선과 비교하거나 기록만 하는 수치. 구할 수 없으면 None이다."""
    def peak(key, a, b):
        return max((r[key] for r in rows if a <= r["ms"] < b), default=None)

    def cpu_pct(a, b):
        """구간의 평균 CPU 사용률(코어 하나 기준 %)"""
        part = [r for r in rows if a <= r["ms"] < b and r["cpu"] is not None]
        if len(part) < 2 or part[-1]["cpu"] < part[0]["cpu"]:
            return None
        return round((part[-1]["cpu"] - part[0]["cpu"]) / (part[-1]["ms"] - part[0]["ms"]) / 10, 3)

    first = kills[0][0] if kills else None
    watch = next((log_ms(l) for l in lines if " trigger watch start" in l), rows[-1]["ms"] + 1)
    ep = next((e for e in eps if first and e[0] <= first + KILL_SLACK_MS and first <= e[1] + KILL_SLACK_MS),
              eps[-1] if eps else None)
    stop = first or (ep[1] + 1 if ep else 0)
    stats = {}
    for l in lines:
        if " stats " in l:
            stats.update(fields(l))
    num = lambda k: int(stats[k]) if k in stats else None

    m["kill_delay_s"] = round(max(first - ep[0], 0) / 1000, 1) if first and ep else None
    m["pressure_s"] = round((ep[1] - ep[0]) / 1000, 1) if ep else 0.0
    m["rss_idle_kb"] = peak("rss", 0, watch)
    m["rss_thrash_kb"] = peak("rss", ep[0], stop) if ep else None
    m["rss_after_kb"] = peak("rss", first + SETTLE_MS, rows[-1]["ms"] + 1) if first else None
    m["cpu_idle_pct"] = cpu_pct(0, watch)
    m["cpu_thrash_pct"] = cpu_pct(ep[0], stop) if ep else None
    m["cpu_after_pct"] = cpu_pct(first + SETTLE_MS, rows[-1]["ms"] + 1) if first else None
    m["majflt"] = rows[-1]["majflt"] - rows[0]["majflt"]
    m["page_faults"] = m["majflt"] + rows[-1]["minflt"] - rows[0]["minflt"]
    for k in ("max_scan_us", "max_delay_ms", "max_check_us", "open_errors", "cand_read_errors"):
        m[k] = num(k)


def main():
    ap = argparse.ArgumentParser(description="VM 검사 1회의 기록을 판정한다")
    ap.add_argument("folder")
    ap.add_argument("--scenario", required=True, choices=("single", "group"))
    ap.add_argument("--mem-total-kb", type=int, help="setup.txt에 MemTotal이 없는 옛 기록에만 쓴다")
    a = ap.parse_args()
    sys.stdout.reconfigure(encoding="utf-8")
    verdict, reason, metrics = judge(a.folder, a.scenario, a.mem_total_kb)
    print(json.dumps({"scenario": a.scenario, "verdict": verdict, "reason": reason, "metrics": metrics},
                     ensure_ascii=False, indent=2))
    return EXIT[verdict]


if __name__ == "__main__":
    sys.exit(main())
