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

    def test_uncertain_and_skip(self):
        call = mock.Mock(side_effect=[{"msg_id": 1}, {"status": "executed", "result": "DENIED"},
                                      {"msg_id": 2}, {"status": "executed", "result": "OK"},
                                      OSError(), {}])
        out = io.StringIO()
        with redirect_stdout(out):
            self.assertEqual(cli.run_batch(self.rows, call, 1), 1)
        self.assertEqual(call.call_count, 6)
        self.assertEqual(call.call_args_list[0].args[-1], "demo-001")
        self.assertEqual(call.call_args_list[-1].args[0], "DELETE")
        for s in ["check_result", "skipped", "uncertain", "session_revoked"]:
            self.assertIn(s, out.getvalue())
        self.assertNotIn("aabbccdd", out.getvalue())

    def test_operator_qr(self):
        key = "A" * 26
        args = argparse.Namespace(lock=self.rows[0][1], action="activate", user="45", until="", spare="", grants="")
        with mock.patch.object(cli, "api") as build, redirect_stdout(Terminal()) as out:
            build.return_value.return_value = {"ticket": key, "redeem_by": "deadline"}
            self.assertEqual(cli.ticket(args), 0)
        build.assert_called_once_with(True)
        self.assertIn("deadline", out.getvalue())
        self.assertNotIn(key, out.getvalue())
        self.assertGreater(len(out.getvalue().splitlines()), 20)


    def test_sync_scope(self):
        args = argparse.Namespace(lock=self.rows[0][1], action="sync", user="45", until="", spare="",
                                  grants=Path(__file__).with_name("example.csv"))
        with mock.patch.object(cli, "api") as build, redirect_stdout(Terminal()):
            with self.assertRaises(ValueError):
                cli.ticket(args)
            build.assert_not_called()
            with mock.patch.object(cli, "parse", return_value=self.rows[:2]):
                build.return_value.return_value = {"ticket": "A" * 26, "redeem_by": "deadline"}
                self.assertEqual(cli.ticket(args), 0)
                self.assertEqual(len(build.return_value.call_args.args[2]["grants"]), 2)
