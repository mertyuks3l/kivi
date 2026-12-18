"""Compatibility with the official redis-cli and redis-benchmark tools.

Skipped when they are not installed (e.g. `apt install redis-tools`).
"""
import shutil
import subprocess
import unittest

from helpers import Server

REDIS_CLI = shutil.which("redis-cli")
REDIS_BENCHMARK = shutil.which("redis-benchmark")


@unittest.skipUnless(REDIS_CLI, "redis-cli not installed")
class RedisCliTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = Server().start()

    @classmethod
    def tearDownClass(cls):
        cls.server.cleanup()

    def cli(self, *args):
        out = subprocess.run([REDIS_CLI, "-p", str(self.server.port), *args],
                             capture_output=True, text=True, timeout=10, check=True)
        return out.stdout.strip()

    def test_basic_session(self):
        self.assertEqual(self.cli("PING"), "PONG")
        self.assertEqual(self.cli("SET", "greeting", "merhaba"), "OK")
        self.assertEqual(self.cli("GET", "greeting"), "merhaba")
        self.assertEqual(self.cli("RPUSH", "l", "a", "b"), "2")
        self.assertEqual(self.cli("LRANGE", "l", "0", "-1"), "a\nb")

    def test_pipe_mode(self):
        commands = "".join("SET pipe:%d %d\r\n" % (i, i) for i in range(1000))
        out = subprocess.run([REDIS_CLI, "-p", str(self.server.port), "--pipe"],
                             input=commands, capture_output=True, text=True, timeout=10)
        self.assertIn("errors: 0, replies: 1000", out.stdout)

    @unittest.skipUnless(REDIS_BENCHMARK, "redis-benchmark not installed")
    def test_benchmark_runs_clean(self):
        out = subprocess.run(
            [REDIS_BENCHMARK, "-p", str(self.server.port), "-q", "-n", "2000",
             "-t", "set,get,incr,lpush,rpush,lpop,rpop,lrange_100,mset"],
            capture_output=True, text=True, timeout=60)
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertIn("SET:", out.stdout)
        self.assertNotIn("ERR", out.stdout)


if __name__ == "__main__":
    unittest.main()
