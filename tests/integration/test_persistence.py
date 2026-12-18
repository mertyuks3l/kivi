"""Append-only file: durability across restarts, rewrite, and crash recovery."""
import os
import time
import unittest

from helpers import Server, wait_until


def aof_server(workdir=None, port=None, fsync="always"):
    return Server("--appendonly", "yes", "--appendfsync", fsync, workdir=workdir, port=port)


class PersistenceTests(unittest.TestCase):
    def setUp(self):
        self.server = aof_server().start()

    def tearDown(self):
        self.server.cleanup()

    def restart(self, sig="term"):
        self.server.stop(sig)
        self.server = aof_server(workdir=self.server.dir, port=self.server.port).start()
        self.server.own_dir = True
        return self.server.client()

    def test_data_survives_restart(self):
        c = self.server.client()
        c.call("SET", "s", "hello")
        c.call("APPEND", "s", " world")
        c.call("INCRBY", "n", 41)
        c.call("INCR", "n")
        c.call("RPUSH", "l", "a", "b", "c")
        c.call("LPOP", "l")
        c.call("SET", "gone", "x")
        c.call("DEL", "gone")
        c.call("MSET", "m1", "1", "m2", "2")
        c.call("RENAME", "m2", "m3")
        c.close()
        c = self.restart()
        self.assertEqual(c.call("GET", "s"), b"hello world")
        self.assertEqual(c.call("GET", "n"), b"42")
        self.assertEqual(c.call("LRANGE", "l", 0, -1), [b"b", b"c"])
        self.assertIsNone(c.call("GET", "gone"))
        self.assertEqual(c.call("MGET", "m1", "m2", "m3"), [b"1", None, b"2"])
        c.close()

    def test_crash_with_fsync_always(self):
        c = self.server.client()
        for i in range(100):
            c.call("SET", "k%d" % i, i)
        c.close()
        c = self.restart(sig="kill")  # SIGKILL: no clean shutdown
        self.assertEqual(c.call("DBSIZE"), 100)
        self.assertEqual(c.call("GET", "k99"), b"99")
        c.close()

    def test_ttl_is_absolute_across_restart(self):
        c = self.server.client()
        c.call("SET", "short", "x", "PX", 300)
        c.call("SET", "long", "x", "EX", 1000)
        c.call("SET", "n", 1, "PX", 300)
        c.call("INCR", "n")  # a write after the TTL must not resurrect the key
        c.close()
        self.server.stop()
        time.sleep(0.5)  # "short" and "n" expire while the server is down
        c = self.restart()
        self.assertIsNone(c.call("GET", "short"))
        self.assertIsNone(c.call("GET", "n"))
        self.assertTrue(990 <= c.call("TTL", "long") <= 1000)
        c.close()

    def test_bgrewriteaof_compacts(self):
        c = self.server.client()
        for i in range(2000):
            c.call("INCR", "counter")
        c.call("RPUSH", "l", *[str(i) for i in range(200)])
        c.call("SET", "ttl", "v", "EX", 1000)
        before = os.path.getsize(self.server.path("appendonly.aof"))
        self.assertEqual(c.call("BGREWRITEAOF"), "Background append only file rewriting started")
        self.assertTrue(wait_until(
            lambda: b"aof_rewrite_in_progress:0" in c.call("INFO", "persistence")))
        self.assertIn(b"aof_last_bgrewrite_status:ok", c.call("INFO", "persistence"))
        c.call("INCR", "counter")  # writes after the rewrite go to the new file
        after = os.path.getsize(self.server.path("appendonly.aof"))
        self.assertLess(after, before / 5)
        c.close()
        c = self.restart()
        self.assertEqual(c.call("GET", "counter"), b"2001")
        self.assertEqual(c.call("LLEN", "l"), 200)
        self.assertEqual(c.call("LINDEX", "l", 199), b"199")
        self.assertGreater(c.call("TTL", "ttl"), 900)
        c.close()

    def test_writes_during_rewrite_are_kept(self):
        c = self.server.client()
        c.call("RPUSH", "big", *["x" * 100] * 50000)  # make the child take a moment
        c.call("BGREWRITEAOF")
        for i in range(500):
            c.call("SET", "during:%d" % i, i)
        self.assertTrue(wait_until(
            lambda: b"aof_rewrite_in_progress:0" in c.call("INFO", "persistence")))
        c.close()
        c = self.restart()
        self.assertEqual(c.call("LLEN", "big"), 50000)
        self.assertEqual(c.call("GET", "during:499"), b"499")
        self.assertEqual(c.call("DBSIZE"), 501)
        c.close()

    def test_truncated_aof_is_recovered(self):
        c = self.server.client()
        c.call("SET", "a", "1")
        c.call("SET", "b", "2")
        c.close()
        self.server.stop()
        with open(self.server.path("appendonly.aof"), "ab") as f:
            f.write(b"*3\r\n$3\r\nSET\r\n$1\r\nc\r\n$5\r\nhal")  # crash mid-write
        c = self.restart()
        self.assertEqual(c.call("MGET", "a", "b", "c"), [b"1", b"2", None])
        self.assertIn("AOF is truncated", self.server.read_log())
        c.call("SET", "d", "4")  # the file is usable again
        c.close()
        c = self.restart()
        self.assertEqual(c.call("GET", "d"), b"4")
        c.close()

    def test_corrupt_aof_refuses_to_start(self):
        self.server.stop()
        with open(self.server.path("appendonly.aof"), "ab") as f:
            f.write(b"*1\r\n?garbage\r\n")
        broken = aof_server(workdir=self.server.dir)
        with self.assertRaises(RuntimeError) as cm:
            broken.start()
        self.assertIn("Bad AOF format", str(cm.exception))
        broken.stop()

    def test_everysec_policy(self):
        self.server.cleanup()
        self.server = aof_server(fsync="everysec").start()
        c = self.server.client()
        c.call("SET", "k", "v")
        self.assertIn(b"aof_fsync:everysec", c.call("INFO", "persistence"))
        c.close()
        c = self.restart()
        self.assertEqual(c.call("GET", "k"), b"v")
        c.close()

    def test_shutdown_command(self):
        c = self.server.client()
        c.call("SET", "k", "v")
        c.send_raw(b"*1\r\n$8\r\nSHUTDOWN\r\n")
        self.server.proc.wait(timeout=5)
        self.assertEqual(self.server.proc.returncode, 0)
        c.close()
        c = self.restart()
        self.assertEqual(c.call("GET", "k"), b"v")
        c.close()


if __name__ == "__main__":
    unittest.main()
