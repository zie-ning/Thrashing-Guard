#!/usr/bin/env python3
"""report.py 시험. run.sh 대신 저장된 기록을 복사해 주므로 VM 없이 돈다."""
import json
import os
import shutil
import tempfile
import unittest

import judge as J
import report as R

HERE = os.path.dirname(os.path.abspath(__file__))
HEAD, BASE = "a" * 40, "b" * 40
# 시나리오별로 합격, 불합격, 무효가 나오는 기록. None은 run.sh가 실패한 경우다
RECORD = {("whole", "P"): "whole", ("whole", "F"): "not-killed", ("whole", "I"): "kernel-oom",
          ("mixed", "P"): "mixed-between-samples", ("mixed", "F"): "wrong-target", ("mixed", "I"): None}


class Flow(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.dir)
        self.history = os.path.join(self.dir, "history.jsonl")

    def verify(self, whole="P", mixed="P"):
        """whole, mixed: 실행할 때마다 차례로 나올 결과. (판정, 실행 목록, 댓글)을 돌려준다."""
        plan, calls = {"whole": list(whole), "mixed": list(mixed)}, []

        def run(commit, scenario, folder):
            calls.append((scenario, "pr" if commit == HEAD else "main"))
            src = RECORD[scenario, plan[scenario].pop(0)]
            if src is None:
                return False
            shutil.copytree(os.path.join(HERE, "fixtures", src), folder)
            path = os.path.join(folder, "setup.txt")
            with open(path, encoding="utf-8") as f:
                setup = f.read()
            if "MemTotal" not in setup:
                with open(path, "a", encoding="utf-8") as f:
                    f.write("\nMemTotal:  984620 kB\n")
            return True

        out = tempfile.mkdtemp(dir=self.dir)
        verdict = R.verify(R.Session(7, HEAD, BASE, out, self.history, run), HEAD)
        self.assertEqual(plan, {"whole": [], "mixed": []}, "정한 횟수만큼 돌리지 않았다")
        with open(os.path.join(out, "comment.md"), encoding="utf-8") as f:
            return verdict, calls, f.read()

    def lines(self):
        with open(self.history, encoding="utf-8") as f:
            return [json.loads(x) for x in f]

    def test_pass(self):
        verdict, calls, text = self.verify()
        self.assertEqual((verdict, calls), (J.PASS, [("whole", "pr"), ("mixed", "pr")]))
        self.assertIn("**VM 검증: 합격** (커밋 `aaaaaaa`, 추가 실행 0회)", text)
        self.assertIn("| 메모리(유휴 / 스래싱 / 종료 후) | 1456 / 1456 / 1456 kB | 1456 / 1456 / 1456 kB |", text)
        self.assertNotIn("합격선", text)
        self.assertNotIn("지난 합격", text)

    def test_invalid_once(self):
        verdict, calls, text = self.verify(whole="IP")
        self.assertEqual((verdict, len(calls)), (J.PASS, 3))
        self.assertIn("추가 실행 1회", text)
        self.assertIn("커널 OOM", text)

    def test_invalid_twice(self):
        verdict, calls, text = self.verify(mixed="II")
        self.assertEqual((verdict, len(calls)), (J.INVALID, 3))
        self.assertIn("VM 실행을 끝내지 못했다", text)

    def test_fail_only_in_pr(self):
        verdict, calls, text = self.verify(whole="FFP")
        self.assertEqual(verdict, J.FAIL)
        self.assertEqual(calls, [("whole", "pr"), ("whole", "pr"), ("whole", "main"), ("mixed", "pr")])
        self.assertIn("이 PR 때문일 가능성", text)
        self.assertIn("`main` `bbbbbbb`: 합격", text)

    def test_fail_in_main_too(self):
        self.assertIn("전부터 있던", self.verify(whole="FFF")[2])

    def test_pass_on_retry_stays_failed(self):
        verdict, _, text = self.verify(whole="FPP")
        self.assertEqual(verdict, J.FAIL)
        self.assertIn("**VM 검증: 불합격**", text)
        self.assertIn("가끔 생기는", text)

    def test_compare_invalid(self):
        self.assertIn("가리지 못했습니다", self.verify(whole="FFI")[2])
        self.assertIn("가리지 못했습니다", self.verify(whole="FIP")[2])

    def test_invalid_then_fail(self):
        verdict, calls, _ = self.verify(whole="IFFP")
        self.assertEqual((verdict, len(calls)), (J.FAIL, 5))

    def test_history_keeps_everything(self):
        self.verify(whole="FPP")
        self.assertEqual([(r["scenario"], r["side"], r["verdict"]) for r in self.lines()],
                         [("whole", "pr", J.FAIL), ("whole", "pr", J.PASS), ("whole", "main", J.PASS), ("mixed", "pr", J.PASS)])

    def test_range(self):
        for _ in range(R.RANGE_MIN):
            self.assertNotIn("지난 합격", self.verify()[2])
        text = self.verify()[2]
        self.assertIn("| | `whole` | 지난 합격 5회 | `mixed` | 지난 합격 5회 |".replace("| |", "|  |"), text)
        # 도구가 바뀌면 이전 기록과 비교하지 않는다
        self.assertEqual(R.past_passes(self.history, "whole", "다른 도구"), [])

    def test_table_shape(self):
        text = self.verify(whole="FFP", mixed="II")[2]
        widths = {l.count("|") for l in text.splitlines() if l.startswith("|")}
        self.assertEqual(widths, {4}, text)


if __name__ == "__main__":
    unittest.main()
