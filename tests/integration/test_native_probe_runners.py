"""Exercise native probe launch paths without requiring a SAI installation."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import runpy
import types
import unittest.mock


class NativeProbeRunnerTest(unittest.TestCase):
    def check_runner(self, name):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            tools = root / 'bin'
            tools.mkdir()
            compiler = tools / 'c++'
            # Substitute only compilation; execute the real runner and its
            # generated executable as separate processes, with a normal PATH.
            compiler.write_text(
                '#!' + sys.executable + '\n'
                'import pathlib, sys\n'
                'output = pathlib.Path(sys.argv[sys.argv.index("-o") + 1])\n'
                'output.write_text("#!" + sys.executable + "\\nprint(\\"probe executed\\")\\n")\n'
                'output.chmod(0o755)\n')
            compiler.chmod(0o755)
            runner = Path(__file__).with_name(name).resolve()
            env = dict(os.environ, PATH=str(tools) + os.pathsep + os.environ['PATH'])
            result = subprocess.run(
                [sys.executable, str(runner), '--sai', str(root),
                 '--runtime', str(root), '--output', 'attachment-probe'],
                cwd=root, env=env, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('probe executed', result.stdout)

    def test_attachment_basename(self):
        self.check_runner('run_bpprot_attachment_vs.py')

    def test_nhg_basename(self):
        self.check_runner('run_bpprot_nhg_vs.py')

    def test_tunnel_rmac_basename(self):
        self.check_runner('run_bpprot_tunnel_rmac_vs.py')


class ConfiguredBuildRunnerTest(unittest.TestCase):
    def test_configdb_runner_needs_no_machine_local_wrapper(self):
        runner = Path(__file__).with_name('run_bpprotorch_configdb.py').resolve()
        bindings = types.ModuleType('swsscommon')
        bindings.swsscommon = unittest.mock.MagicMock()
        exists = Path.exists

        def redis_ready(path):
            return path.name == 'redis.sock' or exists(path)

        def configured_make(command, **kwargs):
            # The simulated configured build supplies standard make only.
            # Compiler/linker and Redis are separate integration prerequisites.
            if command[0] != 'make':
                raise FileNotFoundError('Machine-local build wrappers are unavailable')
            self.assertEqual(kwargs['cwd'], runner.parents[2] / 'orchagent')
            return 'libtool --mode=link g++ -o orchagent orchagent-main.o\n'

        with unittest.mock.patch.dict(sys.modules, {'swsscommon': bindings}), \
             unittest.mock.patch.object(sys, 'argv', [str(runner), '--sai', '/sai', '--runtime', '/runtime']), \
             unittest.mock.patch.object(Path, 'exists', redis_ready), \
             unittest.mock.patch('subprocess.Popen'), \
             unittest.mock.patch('subprocess.run'), \
             unittest.mock.patch('subprocess.check_output', side_effect=configured_make) as make:
            runpy.run_path(str(runner), run_name='__main__')
            make.assert_called_once()


if __name__ == '__main__':
    unittest.main()
