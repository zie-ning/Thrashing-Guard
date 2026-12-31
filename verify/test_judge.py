#!/usr/bin/env python3
"""judge.py 시험. VM 없이 돈다.

fixtures/는 실제 VM에서 얻은 기록이다. group과 not-killed는 2026-12-31, 나머지는 후보가 cgroup이던 때(12-24, 12-28)의
로그다. kernel-oom에는 함께 종료돼야 할 프로세스(sleep) 줄을 더했다. 실제로 얻지 못한 경우는 이 기록을 고쳐서 만든다.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from datetime import datetime, timezone

import judge as J

HERE = os.path.dirname(os.path.abspath(__file__))
MEM_TOTAL_KB = 984620  # 기록을 얻은 VM의 값. 옛 기록에는 적혀 있지 않다


class Case(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.dir)

    def use(self, name):
        for f in os.listdir(os.path.join(HERE, "fixtures", name)):
            shutil.copy(os.path.join(HERE, "fixtures", name, f), self.dir)

    def text(self, name):
        with open(os.path.join(self.dir, name), encoding="utf-8") as f:
            return f.read()

    def write(self, name, text):
        with open(os.path.join(self.dir, name), "w", encoding="utf-8", newline="\n") as f:
            f.write(text)

    def sub(self, name, pattern, new):
        text, n = re.subn(pattern, new, self.text(name), flags=re.M)
        self.assertGreater(n, 0, pattern)
        self.write(name, text)

    def rows(self, change):
        """psi.tsv의 행마다 change(열 목록, 처음부터의 초)를 부른다."""
        rows = [[int(x) for x in l.split()] for l in self.text("psi.tsv").splitlines()]
        t0 = rows[0][0]
        for r in rows:
            change(r, (r[0] - t0) / 1000)
        self.write("psi.tsv", "".join(" ".join(map(str, r)) + "\n" for r in rows))

    def thrash(self, seconds, kill_at=None):
        """200초짜리 기록을 만든다. 40초부터 seconds초 동안 압력 30%, 가용 0이고, 40+kill_at초에 원인을 종료한다."""
        self.use("group")
        t0, full = 1798105540000, 0
        out = []
        for s in range(200):
            busy = 40 <= s < 40 + seconds
            full += 300_000 if busy else 0
            avail = 0 if busy else 400_000
            out.append(f"{t0 + s * 1000} {full} {full} 0 0 0 0 {avail} 0 0 0 0 1456 1456\n")
        self.write("psi.tsv", "".join(out))
        log = [l for l in self.text("tg.log").splitlines() if "judge" not in l and "trigger" not in l]
        stamp = lambda s: datetime.fromtimestamp(t0 / 1000 + s, timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.000Z")
        log.insert(1, f"{stamp(40)} info trigger watch start")
        if kill_at is not None:
            log.insert(2, f"{stamp(40 + kill_at)} warn judge kill cand=docker-hog.scope dry_run=0 result=0 scope=cgroup")
        else:
            self.sub("end.txt", r"^끝 hog: .*$", "끝 hog: 932(tg-load) 933(sleep) ")
        self.write("tg.log", "\n".join(log) + "\n")

    def check(self, verdict, reason="", scenario="group"):
        got = J.judge(self.dir, scenario, MEM_TOTAL_KB)
        self.assertEqual(got[0], verdict, got)
        self.assertIn(reason, got[1])
        return got[2]


class RealRecords(Case):
    def test_group(self):
        self.use("group")
        m = self.check(J.PASS)
        self.assertEqual((m["kill_delay_s"], m["rss_idle_kb"], m["max_scan_us"]), (4.8, 1440, 2453))
        # page fault는 minor와 major를 합친다
        self.assertEqual(m["page_faults"], 0)
        self.rows(lambda r, s: (r.__setitem__(10, r[10] + int(s >= 50) * 3), r.__setitem__(11, int(s >= 60) * 2)))
        self.assertEqual(self.check(J.PASS)["page_faults"], 5)

    def test_single(self):
        self.use("single")
        self.check(J.PASS, scenario="single")

    def test_wrong_target(self):
        """원인을 종료할 수 없는 설정이라 데몬이 docker-app을 종료한 기록"""
        self.use("wrong-target")
        self.check(J.FAIL, "docker-app", scenario="single")

    def test_condition_between_samples(self):
        """조건이 성립하고 종료로 풀리는 일이 1초 기록 사이에 끝난 기록"""
        self.use("single-between-samples")
        m = self.check(J.PASS, scenario="single")
        self.assertIsNotNone(m["kill_delay_s"])

    def test_daemon_never_kills(self):
        """dry-run 데몬으로 스래싱이 179초 이어진 기록"""
        self.use("not-killed")
        self.check(J.FAIL, "종료하지 않았다")

    def test_kernel_oom_first(self):
        self.use("kernel-oom")
        self.check(J.INVALID, "커널 OOM")


class ProcessLog(Case):
    """후보가 프로세스인 로그. 옛 기록의 종료 줄만 지금 형식으로 바꾼다."""

    def kill(self, name, pid, scope):
        self.use(name)
        self.sub("tg.log", r"judge kill cand=.*$",
                 f"judge kill cand=tg-load pid={pid} unit=tgverify dry_run=0 result=0 scope={scope} check_us=90")

    def test_group_not_whole(self):
        self.kill("group", 932, "process why=group_unverified")
        self.check(J.FAIL, "group_unverified")

    def test_process(self):
        self.kill("single", 1122, "process")
        self.check(J.PASS, scenario="single")

    def test_same_name_other_pid(self):
        """원인과 이웃은 이름이 같다. PID로 가린다"""
        self.kill("single", 1100, "process")
        self.check(J.FAIL, "1100", scenario="single")


class Failures(Case):
    def test_daemon_restarted(self):
        self.use("group")
        self.sub("end.txt", r"재시작 0", "재시작 1")
        self.check(J.FAIL, "데몬이 끝까지")

    def test_bystander_vanished_without_log(self):
        """로그에는 없지만 실제로는 사라진 경우"""
        self.use("group")
        self.sub("end.txt", r"^끝 guard: .*$", "끝 guard: ")
        self.check(J.FAIL, "guard")

    def test_single_main_killed(self):
        self.use("single")
        self.sub("end.txt", r"^끝 hog: .*$", "끝 hog: ")
        self.check(J.FAIL, "hog의 메인", scenario="single")

    def test_wrong_target_is_not_hidden_by_oom(self):
        """불합격이 무효보다 먼저다"""
        self.use("wrong-target")
        self.sub("end.txt", r"^OOM 없음$", "[ 1.0] Out of memory: Killed process 1084 (tg-load)")
        self.check(J.FAIL, "docker-app", scenario="single")

    def test_killed_without_condition(self):
        self.use("group")
        self.rows(lambda r, s: r.__setitem__(7, 500_000))
        self.check(J.FAIL, "성립하지 않았는데")

    def test_logged_but_culprit_alive(self):
        self.use("group")
        self.sub("end.txt", r"^끝 hog: .*$", "끝 hog: 932(tg-load) ")
        self.check(J.FAIL, "살아 있다")

    def test_group_member_alive(self):
        """통째로 종료했다고 적었지만 함께 있던 프로세스가 남은 경우. 옛 로그 형식에서도 잡는다"""
        for line in ("cand=tg-load pid=932 unit=tgverify dry_run=0 result=0 scope=group",
                     "cand=docker-hog.scope dry_run=0 result=0 scope=cgroup"):
            self.use("group")
            self.sub("tg.log", r"judge kill cand=.*$", f"judge kill {line}")
            self.check(J.PASS)
            self.sub("end.txt", r"^끝 hog: .*$", "끝 hog: 933(sleep) ")
            self.check(J.FAIL, "933")

    def test_pressure_remains(self):
        self.use("group")
        self.rows(lambda r, s: r.__setitem__(2, r[2] + int(max(0, s - 130) * 200_000)))
        self.check(J.FAIL, "압력이 풀리지")

    def test_limits(self):
        self.use("group")
        self.rows(lambda r, s: r.__setitem__(12, 2049))
        self.check(J.FAIL, "VmRSS")
        self.use("group")
        self.sub("tg.log", r"max_scan_us=\d+", "max_scan_us=1000000")
        self.check(J.FAIL, "스캔")


class Deadline(Case):
    """압력을 40초에 주므로 10초 평균이 10%를 넘는 43초쯤 조건이 성립한다."""

    def test_never_killed(self):
        self.thrash(90)
        self.check(J.FAIL, "종료하지 않았다")

    def test_oom_after_deadline_is_failure(self):
        self.thrash(90)
        self.sub("end.txt", r"^OOM 없음$", "[ 1.0] Out of memory: Killed process 932 (tg-load)")
        self.check(J.FAIL, "종료하지 않았다")

    def test_dry_run_or_failed_kill_does_not_count(self):
        for old, new in (("dry_run=0", "dry_run=1"), ("result=0", "result=-95")):
            self.thrash(90, kill_at=12)
            self.sub("tg.log", old, new)
            self.check(J.FAIL, "종료하지 않았다")

    def test_too_late(self):
        self.thrash(75, kill_at=75)
        self.check(J.FAIL, "종료하지 않았다")

    def test_slow_but_in_time(self):
        self.thrash(50, kill_at=50)
        self.assertGreater(self.check(J.PASS)["kill_delay_s"], 40)

    def test_short_thrash_is_invalid(self):
        self.thrash(40)
        self.check(J.INVALID, "1분 이어지지")


class Missing(Case):
    def test_file(self):
        for name in ("setup.txt", "psi.tsv", "tg.log", "end.txt"):
            self.use("group")
            os.remove(os.path.join(self.dir, name))
            self.check(J.INVALID, name)

    def test_partial(self):
        for name, pattern in (("end.txt", r"^데몬 .*\n"), ("end.txt", r"^끝 app.*\n"), ("setup.txt", r"^proc hog.*\n"),
                              ("setup.txt", r"^proc hog \d+ sleep .*\n"),
                              ("tg.log", r"^.* scan stats .*\n")):
            self.use("group")
            self.sub(name, pattern, "")
            self.check(J.INVALID)

    def test_recording_gap(self):
        self.use("group")
        self.write("psi.tsv", "".join(l + "\n" for i, l in enumerate(self.text("psi.tsv").splitlines())
                                      if not 100 <= i < 110))
        self.check(J.INVALID, "끊겼다")

    def test_mem_total(self):
        self.use("group")
        self.assertEqual(J.judge(self.dir, "group")[0], J.PASS)
        self.sub("setup.txt", r"^MemTotal:.*\n", "")
        self.assertEqual(J.judge(self.dir, "group")[0], J.INVALID)


class Cpu(Case):
    def test_percent(self):
        """1초마다 10 ms씩 쓰면 코어 하나의 1%다. CPU 열이 없는 옛 기록은 None이다."""
        self.use("group")
        self.rows(lambda r, s: r.__delitem__(slice(14, None)))
        self.assertIsNone(self.check(J.PASS)["cpu_idle_pct"])
        self.rows(lambda r, s: r.append(int(s * 10_000)))
        m = self.check(J.PASS)
        for k in ("cpu_idle_pct", "cpu_thrash_pct", "cpu_after_pct"):
            self.assertAlmostEqual(m[k], 1.0, places=2)


class Command(Case):
    def test_exit_codes(self):
        for name, scenario, code in (("group", "group", 0), ("wrong-target", "single", 10), ("kernel-oom", "group", 20)):
            r = subprocess.run([sys.executable, os.path.join(HERE, "judge.py"), os.path.join(HERE, "fixtures", name),
                                "--scenario", scenario, "--mem-total-kb", str(MEM_TOTAL_KB)], capture_output=True)
            self.assertEqual(r.returncode, code, r.stderr)


if __name__ == "__main__":
    unittest.main()
