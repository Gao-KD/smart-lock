import argparse
import io
import os
from contextlib import redirect_stdout
from pathlib import Path
from unittest import TestCase, mock

import iotctl as cli


class Terminal(io.StringIO):
    def isatty(self):
        return True


class Integration(TestCase):
    def setUp(self):
        self.example = Path(__file__).with_name("example.csv").read_text()
        self.rows = cli.parse(io.StringIO(self.example))

    def test_validation(self):
        for bad in (self.example.replace("demo-002", "demo-001"), self.example.replace("aabbccdd", "00"),
                    self.example.replace("2035", "2001"), self.example.replace(",13,", ",65536,")):
            with self.assertRaises(ValueError):
                cli.parse(io.StringIO(bad))
        with mock.patch.dict(os.environ, SL_URL="http://iot.school.example", SL_IOT_TOKEN="x" * 32):
            with self.assertRaises(ValueError):
                cli.api()

    def test_phone(self):
        head = ",".join(cli.FIELDS) + "\n"
        row = "p-1,5a00000000010101,grant,45,phone,{},,2035-07-01T12:00:00+08:00\n"
        body = cli.parse(io.StringIO(head + row.format("")))[0][2]
        self.assertEqual(body, {"action": "grant", "user_id": 45, "kind": "phone", "valid_to": "2035-07-01T12:00:00+08:00"})
        with self.assertRaises(ValueError):
            cli.parse(io.StringIO(head + row.format("aabbccdd")))

    def run_batch(self, answers, wait=1):
        def call(method, path, body=None, key=None):
            calls.append((method, path, key))
            answer = answers.get(key or path, {})
            if isinstance(answer, Exception):
                raise answer
            return answer
        calls, out = [], io.StringIO()
        with redirect_stdout(out), mock.patch.object(cli.time, "sleep"):
            code = cli.run_batch(self.rows, call, wait)
        self.assertNotIn("aabbccdd", out.getvalue())
        return code, calls, out.getvalue()

    def test_batch(self):
        code, calls, out = self.run_batch({
            "demo-001": {"job_id": 1}, "jobs/1": {"done": True, "ok": False, "items": [{"state": "rejected", "lock_result": "NO_SPACE"}]},
            "demo-002": {"job_id": 2}, "jobs/2": {"done": True, "ok": True, "items": []},
            "demo-003": {"job_id": 3}, "jobs/3": {"done": True, "ok": True}})
        self.assertEqual(code, 1)
        self.assertEqual(calls[0], ("POST", f"locks/{self.rows[0][1]}/credentials", "demo-001"))
        self.assertIn("DELETE", [c[0] for c in calls])
        for s in ["check_result", "NO_SPACE", '"ok"', "session_revoked"]:
            self.assertIn(s, out)

    def test_lost_answer_keeps_order(self):
        lock = self.rows[0][1]
        self.rows = [(k, lock, b) for k, _, b in self.rows]
        code, calls, out = self.run_batch({"demo-001": OSError()})
        self.assertEqual((code, len(calls)), (1, 1))
        self.assertIn("uncertain", out)
        self.assertEqual(out.count("skipped"), len(self.rows) - 1)

    def test_offline_lock_is_reported_as_pending(self):
        self.rows = self.rows[:1]
        code, _, out = self.run_batch({"demo-001": {"job_id": 1}, "jobs/1": {"done": False}}, wait=0)
        self.assertEqual(code, 1)
        self.assertIn("pending", out)

    def test_operator_qr(self):
        key = "A" * 26
        args = argparse.Namespace(lock=self.rows[0][1], action="activate", user="45", until="", spare="", dead="", keep_panel=False, grants="")
        with mock.patch.object(cli, "api") as build, redirect_stdout(Terminal()) as out:
            build.return_value.return_value = {"ticket": key, "redeem_by": "deadline"}
            self.assertEqual(cli.ticket(args), 0)
        build.assert_called_once_with(True)
        self.assertIn("deadline", out.getvalue())
        self.assertNotIn(key, out.getvalue())
        self.assertGreater(len(out.getvalue().splitlines()), 20)


    def test_sync_scope(self):
        args = argparse.Namespace(lock=self.rows[0][1], action="sync", user="45", until="", spare="", dead="", keep_panel=False,
                                  grants=Path(__file__).with_name("example.csv"))
        with mock.patch.object(cli, "api") as build, redirect_stdout(Terminal()):
            with self.assertRaises(ValueError):
                cli.ticket(args)
            build.assert_not_called()
            with mock.patch.object(cli, "parse", return_value=self.rows[:2]):
                build.return_value.return_value = {"ticket": "A" * 26, "redeem_by": "deadline"}
                self.assertEqual(cli.ticket(args), 0)
                self.assertEqual(len(build.return_value.call_args.args[2]["grants"]), 2)
