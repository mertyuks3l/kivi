"""Command behaviour, compared against what Redis returns for the same calls."""
import time
import unittest

from helpers import ReplyError, Server


class CommandTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = Server().start()

    @classmethod
    def tearDownClass(cls):
        cls.server.cleanup()

    def setUp(self):
        self.c = self.server.client()
        self.c.call("FLUSHALL")

    def tearDown(self):
        self.c.close()

    def assertError(self, prefix, *args):
        with self.assertRaises(ReplyError) as cm:
            self.c.call(*args)
        self.assertTrue(str(cm.exception).startswith(prefix), str(cm.exception))

    # -- connection
    def test_ping_echo(self):
        self.assertEqual(self.c.call("PING"), "PONG")
        self.assertEqual(self.c.call("PING", "hi"), b"hi")
        self.assertEqual(self.c.call("ECHO", "x y"), b"x y")
        self.assertEqual(self.c.call("ping"), "PONG")  # case-insensitive

    def test_unknown_and_arity(self):
        self.assertError("ERR unknown command 'NOPE'", "NOPE")
        self.assertError("ERR wrong number of arguments for 'get'", "GET")
        self.assertError("ERR wrong number of arguments for 'get'", "GET", "a", "b")

    # -- strings
    def test_set_get(self):
        self.assertIsNone(self.c.call("GET", "k"))
        self.assertEqual(self.c.call("SET", "k", "v"), "OK")
        self.assertEqual(self.c.call("GET", "k"), b"v")
        binary = bytes(range(256))
        self.c.call("SET", "bin", binary)
        self.assertEqual(self.c.call("GET", "bin"), binary)

    def test_set_nx_xx_get(self):
        self.assertIsNone(self.c.call("SET", "k", "1", "XX"))
        self.assertEqual(self.c.call("SET", "k", "1", "NX"), "OK")
        self.assertIsNone(self.c.call("SET", "k", "2", "NX"))
        self.assertEqual(self.c.call("GET", "k"), b"1")
        self.assertEqual(self.c.call("SET", "k", "3", "XX", "GET"), b"1")
        self.assertEqual(self.c.call("GET", "k"), b"3")
        self.assertIsNone(self.c.call("SET", "new", "x", "GET"))
        self.assertError("ERR syntax error", "SET", "k", "v", "NX", "XX")
        self.assertError("ERR syntax error", "SET", "k", "v", "BOGUS")

    def test_set_ex_px_keepttl(self):
        self.c.call("SET", "k", "v", "EX", 100)
        self.assertTrue(98 <= self.c.call("TTL", "k") <= 100)
        self.c.call("SET", "k", "v", "PX", 5000)
        self.assertTrue(4000 < self.c.call("PTTL", "k") <= 5000)
        self.c.call("SET", "k", "v2", "KEEPTTL")
        self.assertGreater(self.c.call("PTTL", "k"), 0)
        self.c.call("SET", "k", "v3")
        self.assertEqual(self.c.call("TTL", "k"), -1)
        self.assertError("ERR invalid expire time", "SET", "k", "v", "EX", 0)
        self.assertError("ERR value is not an integer", "SET", "k", "v", "EX", "abc")
        self.assertError("ERR syntax error", "SET", "k", "v", "EX", 10, "KEEPTTL")

    def test_incr_family(self):
        self.assertEqual(self.c.call("INCR", "n"), 1)
        self.assertEqual(self.c.call("INCRBY", "n", 10), 11)
        self.assertEqual(self.c.call("DECR", "n"), 10)
        self.assertEqual(self.c.call("DECRBY", "n", 20), -10)
        self.c.call("SET", "s", "abc")
        self.assertError("ERR value is not an integer", "INCR", "s")
        self.c.call("SET", "big", "9223372036854775807")
        self.assertError("ERR increment or decrement would overflow", "INCR", "big")
        self.assertError("ERR value is not an integer", "INCRBY", "n", "1.5")

    def test_incr_keeps_ttl(self):
        self.c.call("SET", "n", 1, "EX", 100)
        self.c.call("INCR", "n")
        self.assertGreater(self.c.call("TTL", "n"), 0)

    def test_append_strlen(self):
        self.assertEqual(self.c.call("APPEND", "k", "hello"), 5)
        self.assertEqual(self.c.call("APPEND", "k", " world"), 11)
        self.assertEqual(self.c.call("GET", "k"), b"hello world")
        self.assertEqual(self.c.call("STRLEN", "k"), 11)
        self.assertEqual(self.c.call("STRLEN", "missing"), 0)

    def test_mset_mget(self):
        self.assertEqual(self.c.call("MSET", "a", 1, "b", 2), "OK")
        self.c.call("RPUSH", "l", "x")
        self.assertEqual(self.c.call("MGET", "a", "nope", "b", "l"), [b"1", None, b"2", None])
        self.assertError("ERR wrong number of arguments", "MSET", "a", 1, "b")

    # -- keyspace
    def test_del_exists_type(self):
        self.c.call("MSET", "a", 1, "b", 2)
        self.c.call("RPUSH", "l", "x")
        self.assertEqual(self.c.call("EXISTS", "a", "b", "c", "a"), 3)
        self.assertEqual(self.c.call("TYPE", "a"), "string")
        self.assertEqual(self.c.call("TYPE", "l"), "list")
        self.assertEqual(self.c.call("TYPE", "zz"), "none")
        self.assertEqual(self.c.call("DEL", "a", "b", "c"), 2)
        self.assertEqual(self.c.call("DBSIZE"), 1)
        self.assertEqual(self.c.call("UNLINK", "l"), 1)

    def test_keys_glob(self):
        self.c.call("MSET", "user:1", "a", "user:2", "b", "order:1", "c", "user:10", "d")
        self.assertEqual(sorted(self.c.call("KEYS", "user:*")), [b"user:1", b"user:10", b"user:2"])
        self.assertEqual(sorted(self.c.call("KEYS", "user:?")), [b"user:1", b"user:2"])
        self.assertEqual(self.c.call("KEYS", "*:[o]*"), [])
        self.assertEqual(len(self.c.call("KEYS", "*")), 4)

    def test_rename(self):
        self.c.call("SET", "a", "1", "EX", 100)
        self.c.call("SET", "b", "old")
        self.assertEqual(self.c.call("RENAME", "a", "b"), "OK")
        self.assertIsNone(self.c.call("GET", "a"))
        self.assertEqual(self.c.call("GET", "b"), b"1")
        self.assertGreater(self.c.call("TTL", "b"), 0)  # TTL moves with the key
        self.assertError("ERR no such key", "RENAME", "missing", "x")

    def test_wrongtype(self):
        self.c.call("RPUSH", "l", "x")
        self.c.call("SET", "s", "x")
        self.assertError("WRONGTYPE", "GET", "l")
        self.assertError("WRONGTYPE", "APPEND", "l", "x")
        self.assertError("WRONGTYPE", "LPUSH", "s", "x")
        self.assertError("WRONGTYPE", "LRANGE", "s", 0, -1)
        self.assertError("WRONGTYPE", "SET", "l", "x", "GET")

    # -- expiry
    def test_expire_ttl_persist(self):
        self.assertEqual(self.c.call("EXPIRE", "missing", 10), 0)
        self.assertEqual(self.c.call("TTL", "missing"), -2)
        self.c.call("SET", "k", "v")
        self.assertEqual(self.c.call("TTL", "k"), -1)
        self.assertEqual(self.c.call("EXPIRE", "k", 100), 1)
        self.assertEqual(self.c.call("TTL", "k"), 100)
        self.assertEqual(self.c.call("PERSIST", "k"), 1)
        self.assertEqual(self.c.call("PERSIST", "k"), 0)
        self.assertEqual(self.c.call("TTL", "k"), -1)
        self.assertEqual(self.c.call("PEXPIREAT", "k", int(time.time() * 1000) + 60000), 1)
        self.assertGreater(self.c.call("PTTL", "k"), 50000)
        self.assertEqual(self.c.call("EXPIREAT", "k", 1), 1)  # in the past: deleted
        self.assertEqual(self.c.call("EXISTS", "k"), 0)
        self.c.call("SET", "k", "v")
        self.assertEqual(self.c.call("EXPIRE", "k", -1), 1)
        self.assertEqual(self.c.call("EXISTS", "k"), 0)
        self.assertError("ERR invalid expire time", "EXPIRE", "k", "9223372036854775807")

    def test_lazy_expiry(self):
        self.c.call("SET", "k", "v", "PX", 50)
        self.assertEqual(self.c.call("GET", "k"), b"v")
        time.sleep(0.1)
        self.assertIsNone(self.c.call("GET", "k"))
        self.assertEqual(self.c.call("TTL", "k"), -2)

    def test_active_expiry(self):
        # Keys that are never read again still disappear on their own.
        for i in range(500):
            self.c.send_raw(b"*5\r\n$3\r\nSET\r\n$%d\r\ntmp%d\r\n$1\r\nx\r\n$2\r\nPX\r\n$2\r\n50\r\n"
                            % (len(str(i)) + 3, i))
        for _ in range(500):
            self.c.read_reply()
        self.c.call("SET", "keep", "x")
        self.assertEqual(self.c.call("DBSIZE"), 501)
        deadline = time.time() + 5
        while time.time() < deadline and self.c.call("DBSIZE") > 1:
            time.sleep(0.05)
        self.assertEqual(self.c.call("DBSIZE"), 1)
        info = self.c.call("INFO", "stats").decode()
        self.assertIn("expired_keys:", info)

    # -- lists
    def test_list_push_pop(self):
        self.assertEqual(self.c.call("RPUSH", "l", "a", "b", "c"), 3)
        self.assertEqual(self.c.call("LPUSH", "l", "z", "y"), 5)
        self.assertEqual(self.c.call("LRANGE", "l", 0, -1), [b"y", b"z", b"a", b"b", b"c"])
        self.assertEqual(self.c.call("LPOP", "l"), b"y")
        self.assertEqual(self.c.call("RPOP", "l"), b"c")
        self.assertEqual(self.c.call("LPOP", "l", 2), [b"z", b"a"])
        self.assertEqual(self.c.call("LLEN", "l"), 1)
        self.assertEqual(self.c.call("RPOP", "l", 10), [b"b"])
        self.assertEqual(self.c.call("EXISTS", "l"), 0)  # empty lists are removed
        self.assertIsNone(self.c.call("LPOP", "l"))
        self.assertIsNone(self.c.call("LPOP", "l", 2))
        self.assertError("ERR value is out of range", "LPOP", "l", -1)

    def test_lrange_lindex_edges(self):
        self.c.call("RPUSH", "l", *[str(i) for i in range(10)])
        self.assertEqual(self.c.call("LRANGE", "l", -3, -1), [b"7", b"8", b"9"])
        self.assertEqual(self.c.call("LRANGE", "l", 8, 100), [b"8", b"9"])
        self.assertEqual(self.c.call("LRANGE", "l", -100, 1), [b"0", b"1"])
        self.assertEqual(self.c.call("LRANGE", "l", 5, 2), [])
        self.assertEqual(self.c.call("LRANGE", "l", 20, 30), [])
        self.assertEqual(self.c.call("LRANGE", "missing", 0, -1), [])
        self.assertEqual(self.c.call("LINDEX", "l", 0), b"0")
        self.assertEqual(self.c.call("LINDEX", "l", -1), b"9")
        self.assertIsNone(self.c.call("LINDEX", "l", 10))
        self.assertIsNone(self.c.call("LINDEX", "l", -11))

    # -- server
    def test_info_and_config(self):
        info = self.c.call("INFO").decode()
        for field in ("kivi_version:", "connected_clients:", "used_memory:", "aof_enabled:0"):
            self.assertIn(field, info)
        self.assertNotIn("# Memory", self.c.call("INFO", "server").decode())
        self.assertEqual(self.c.call("CONFIG", "GET", "appendonly"), [b"appendonly", b"no"])
        self.assertEqual(self.c.call("CONFIG", "GET", "nothing*"), [])
        self.assertError("ERR CONFIG SET is not supported", "CONFIG", "SET", "x", "y")

    def test_select(self):
        self.assertEqual(self.c.call("SELECT", 0), "OK")
        self.assertError("ERR DB index is out of range", "SELECT", 1)


if __name__ == "__main__":
    unittest.main()
