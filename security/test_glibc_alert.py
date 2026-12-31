#!/usr/bin/env python3
"""glibc_alert.py 시험. OSV와 GitHub 대신 정해 둔 답을 주므로 네트워크 없이 돈다."""
import contextlib
import io
import json
import unittest
from unittest import mock

import glibc_alert as G


def cve(name, severity=None):
    v = {"id": f"UBUNTU-{name}"}
    if severity:
        v["severity"] = [{"type": "CVSS_V3", "score": "CVSS:3.1/..."}, {"type": "Ubuntu", "score": severity}]
    return v


def usn(name, *cves):
    return {"id": name, "upstream": [*cves, *(f"UBUNTU-{c}" for c in cves)]}


def release(tag, day, *files, **kw):
    return {"tag_name": tag, "draft": False, "prerelease": False, "published_at": f"2027-01-{day:02}T00:00:00Z",
            "assets": [{"name": n} for n in files], **kw}


V1 = release("v0.1.0", 1, "thrash-guard-glibc-2.39-0ubuntu8.14")


class Scan(unittest.TestCase):
    """이슈를 기억하는 가짜 GitHub으로 여러 날을 이어서 돌린다."""

    def setUp(self):
        self.releases, self.tags, self.vulns, self.issues = [V1], ["v0.1.0"], [], []
        self.canary = [usn(G.CANARY[1])]
        for name, fake in (("gh", self.gh), ("query", self.query)):
            p = mock.patch.object(G, name, fake)
            p.start()
            self.addCleanup(p.stop)

    def query(self, version):
        return self.canary if version == G.CANARY[0] else self.vulns

    def gh(self, *args, stdin=None):
        if args[0] == "api":
            return json.dumps([{"name": t} for t in self.tags] if "/tags?" in args[-1] else self.releases)
        if args[:2] == ("issue", "list"):
            self.assertIn("all", args)   # 닫힌 이슈까지 봐야 한다
            return json.dumps([{"body": b} for b in self.issues])
        if args[:2] == ("issue", "create"):
            self.issues.append(stdin)
        return ""

    def scan(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            G.scan()
        return dict(line.split("=", 1) for line in out.getvalue().splitlines())

    def fail(self):
        with mock.patch.dict("os.environ", GITHUB_REPOSITORY="o/r", GITHUB_RUN_ID="1"):
            out = self.scan()
            G.failed(out["tag"], out["fixes"].split())

    def test_nothing(self):
        self.assertEqual(self.scan(), {})
        self.assertEqual(self.issues, [])

    def test_no_release(self):
        self.releases = []
        self.assertEqual(self.scan(), {})

    def test_severity(self):
        self.vulns = [cve("CVE-1-1", "medium"), cve("CVE-1-2", "low"), cve("CVE-1-3", "negligible"),
                      cve("CVE-1-4", "high"), cve("CVE-1-5", "critical"), cve("CVE-1-6")]
        self.scan()
        self.assertEqual(len(self.issues), 1)   # 하루치는 이슈 하나로 묶는다
        self.assertEqual(G.alerted(self.issues), {"UBUNTU-CVE-1-4", "UBUNTU-CVE-1-5", "UBUNTU-CVE-1-6"})

    def test_no_repeat(self):
        self.vulns = [cve("CVE-1-1", "high")]
        self.scan()
        self.scan()
        self.assertEqual(len(self.issues), 1)
        self.vulns.append(cve("CVE-1-10", "high"))   # 앞부분이 같은 번호를 이미 알린 것으로 보면 안 된다
        self.scan()
        self.assertEqual(G.MARK.findall(self.issues[1]), ["UBUNTU-CVE-1-10"])

    def test_raised_later(self):
        self.vulns = [cve("CVE-1-1", "medium")]
        self.scan()
        self.assertEqual(self.issues, [])
        self.vulns = [cve("CVE-1-1", "high")]
        self.scan()
        self.assertEqual(len(self.issues), 1)

    def test_fix_after_unfixed(self):
        """미수정으로 알린 취약점도 수정판이 나오면 릴리스한다. 심각도는 보지 않고, 이슈는 만들지 않는다."""
        self.vulns = [cve("CVE-1-1", "high")]
        self.scan()
        self.vulns += [usn("USN-1-1", "CVE-1-1"), usn("USN-2-1", "CVE-1-2"), cve("CVE-1-2", "low")]
        self.assertEqual(self.scan(), {"tag": "v0.1.1", "fixes": "USN-1-1 USN-2-1"})
        self.assertEqual(len(self.issues), 1)

    def test_covered_by_fix(self):
        self.vulns = [cve("CVE-1-1", "high"), usn("USN-1-1", "CVE-1-1")]
        self.scan()
        self.assertEqual(self.issues, [])

    def test_failed_release_not_retried(self):
        self.vulns = [usn("USN-1-1", "CVE-1-1")]
        self.fail()
        self.assertIn("릴리스하지 않았습니다", self.issues[0])
        self.assertEqual(self.scan(), {})
        self.vulns.append(usn("USN-2-1"))   # 새 수정판이 나오면 앞서 실패한 것까지 함께 릴리스한다
        self.assertEqual(self.scan()["fixes"], "USN-1-1 USN-2-1")

    def test_tag_taken(self):
        self.tags.append("v0.1.1")
        self.vulns = [usn("USN-1-1")]
        self.assertEqual(self.scan()["tag"], "v0.1.2")

    def test_broken_lookup(self):
        """OSV가 엉뚱하게 빈 답을 주면 안전하다고 여기지 않는다."""
        self.canary = []
        with self.assertRaises(SystemExit):
            self.scan()

    def test_check(self):
        with contextlib.redirect_stdout(io.StringIO()):
            G.check("x")
        self.vulns = [usn("USN-1-1")]
        with self.assertRaises(SystemExit):
            G.check("x")


class Current(unittest.TestCase):
    def test_latest(self):
        old, new = V1, release("v0.1.1", 2, "thrash-guard-glibc-2.39-0ubuntu8.15")
        draft = release("v0.2.0", 3, draft=True)
        self.assertEqual(G.current([draft, old, new]), ("v0.1.1", "2.39-0ubuntu8.15"))

    def test_missing_file(self):
        with self.assertRaises(SystemExit):
            G.current([release("v0.1.0", 1)])

    def test_next_tag(self):
        self.assertEqual(G.next_tag("v1.2.9", set()), "v1.2.10")
        with self.assertRaises(SystemExit):
            G.next_tag("v1", set())


if __name__ == "__main__":
    unittest.main()
