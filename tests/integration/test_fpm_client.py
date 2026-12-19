"""Check that the DVS peer distinguishes server EOF from received data."""
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import unittest


class FpmClientTest(unittest.TestCase):
    def check_disconnect(self, unexpected_data=False):
        with tempfile.TemporaryDirectory() as directory, socket.socket() as listener:
            root = Path(directory)
            listener.bind(('127.0.0.1', 0))
            listener.listen()
            listener.settimeout(5)
            client = Path(__file__).parents[1] / 'dvs_test_tools' / 'fpm_client.py'
            process = subprocess.Popen(
                [sys.executable, str(client), directory, '--port', str(listener.getsockname()[1])],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                peer, _ = listener.accept()
                with peer:
                    if unexpected_data:
                        peer.sendall(b'x')
                    else:
                        peer.shutdown(socket.SHUT_WR)
                    (root / 'command.json').write_text(json.dumps(
                        {'sequence': 1, 'expect_disconnect': True}))
                    deadline = time.monotonic() + 5
                    while time.monotonic() < deadline:
                        ack = root / 'ack.json'
                        result = json.loads(ack.read_text()) if ack.exists() else {}
                        if result.get('sequence') == 1:
                            break
                        time.sleep(0.01)
                    else:
                        self.fail('Peer did not acknowledge disconnect check')
                    if unexpected_data:
                        self.assertIn('error', result)
                        self.assertNotEqual(process.wait(timeout=5), 0)
                    else:
                        self.assertTrue(result.get('closed'), result)
                        self.assertEqual(process.wait(timeout=5), 0)
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=5)

    def test_server_eof(self):
        self.check_disconnect()

    def test_received_data_is_not_eof(self):
        self.check_disconnect(unexpected_data=True)


if __name__ == '__main__':
    unittest.main()
