"""Exercise Automake reporting through the real gtest runner entrypoint."""
import os
from pathlib import Path
import runpy
import resource
import sys
import tempfile
import unittest
from unittest import mock


RUNNER = Path(__file__).resolve().parents[2] / "run-gtest-suite.py"


class GtestResultReportingTest(unittest.TestCase):
    def run_fixture(self, cases, returncode):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            # A child executable supplies the standard gtest XML contract;
            # parsing, argument handling and TRS output are the real runner.
            binary = root / "fixture.py"
            xml = '<testsuites><testsuite name="Fixture">'+cases+'</testsuite></testsuites>'
            binary.write_text(
                "import pathlib,sys\n"
                "output=next(a.split('xml:',1)[1] for a in sys.argv if a.startswith('--gtest_output=xml:'))\n"
                f"pathlib.Path(output).write_text({xml!r})\n"
                f"sys.exit({returncode})\n"
            )
            arguments = [str(RUNNER), "--test-name", "fixture", "--log-file", str(root/"run.log"),
                         "--trs-file", str(root/"run.trs"), sys.executable, str(binary)]
            previous = Path.cwd()
            limits = resource.getrlimit(resource.RLIMIT_NOFILE)
            try:
                os.chdir(root)
                with mock.patch.object(sys, "argv", arguments), self.assertRaises(SystemExit) as result:
                    runpy.run_path(str(RUNNER), run_name="__main__")
                self.assertEqual(result.exception.code, returncode)
                return (root/"run.trs").read_text().splitlines()
            finally:
                os.chdir(previous)
                resource.setrlimit(resource.RLIMIT_NOFILE, limits)

    def test_failure_and_error_take_precedence_over_skip(self):
        cases = (
            '<testcase name="disabled" result="suppressed"/>'
            '<testcase name="skip_result" result="skipped"/>'
            '<testcase name="skip_child" result="completed"><skipped/></testcase>'
            '<testcase name="failure" result="completed"><failure/></testcase>'
            '<testcase name="error" result="completed"><error/></testcase>'
            '<testcase name="failed_skip" result="skipped"><failure/><skipped/></testcase>'
            '<testcase name="failed_disabled" result="suppressed"><failure/></testcase>'
        )
        self.assertEqual(self.run_fixture(cases, 1), [
            ":test-result: SKIP Fixture:disabled", ":test-result: SKIP Fixture:skip_result",
            ":test-result: SKIP Fixture:skip_child", ":test-result: FAIL Fixture:failure",
            ":test-result: FAIL Fixture:error", ":test-result: FAIL Fixture:failed_skip",
            ":test-result: FAIL Fixture:failed_disabled",
        ])

    def test_success_and_properties_are_not_failures(self):
        cases = ('<testcase name="pass" result="completed"/>'
                 '<testcase name="properties"><properties><property name="note" value="ok"/></properties></testcase>')
        self.assertEqual(self.run_fixture(cases, 0), [
            ":test-result: PASS Fixture:pass", ":test-result: PASS Fixture:properties",
        ])


if __name__ == "__main__":
    unittest.main()
