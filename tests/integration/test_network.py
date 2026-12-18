"""Networking behaviour: pipelining, partial reads, large values, many clients."""
import socket
import threading
import time
import unittest

from helpers import Client, ReplyError, Server, encode, wait_until


class NetworkTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = Server("--maxclients", "300").start()

    @classmethod
    def tearDownClass(cls):
        cls.server.cleanup()

    def setUp(self):
        self.c = self.server.client()
        self.c.call("FLUSHALL")

    def tearDown(self):
        self.c.close()

    def test_pipelining(self):
        n = 10000
        payload = b"".join(encode("INCR", "counter") for _ in range(n))
        self.c.send_raw(payload)
        replies = [self.c.read_reply() for _ in range(n)]
        self.assertEqual(replies, list(range(1, n + 1)))

    def test_byte_by_byte(self):
        data = encode("SET", "slow", "value") + encode("GET", "slow")
        for b in data:
            self.c.send_raw(bytes([b]))
            time.sleep(0.0005)
        self.assertEqual(self.c.read_reply(), "OK")
        self.assertEqual(self.c.read_reply(), b"value")

    def test_inline_commands(self):
        self.c.send_raw(b"SET inline works\r\nGET inline\r\nPING\n")
        self.assertEqual(self.c.read_reply(), "OK")
        self.assertEqual(self.c.read_reply(), b"works")
        self.assertEqual(self.c.read_reply(), "PONG")

    def test_large_value(self):
        value = bytes(range(256)) * 16384  # 4 MiB
        self.assertEqual(self.c.call("SET", "big", value), "OK")
        self.assertEqual(self.c.call("GET", "big"), value)
        self.assertEqual(self.c.call("STRLEN", "big"), len(value))

    def test_large_pipelined_reply(self):
        # Replies bigger than the socket buffer exercise the EPOLLOUT path.
        value = b"x" * (1 << 20)
        self.c.call("SET", "big", value)
        self.c.send_raw(encode("GET", "big") * 20)
        for _ in range(20):
            self.assertEqual(self.c.read_reply(), value)

    def test_protocol_error_closes_connection(self):
        bad = Client(self.server.port)
        bad.send_raw(b"*1\r\n+notabulk\r\n")
        reply = bad.read_reply()
        self.assertIsInstance(reply, ReplyError)
        self.assertIn("Protocol error", str(reply))
        with self.assertRaises(ConnectionError):
            bad.read_reply()
        bad.close()
        self.assertEqual(self.c.call("PING"), "PONG")  # server unaffected

    def test_quit(self):
        q = Client(self.server.port)
        self.assertEqual(q.call("QUIT"), "OK")
        with self.assertRaises(ConnectionError):
            q.read_reply()
        q.close()

    def test_concurrent_clients(self):
        errors = []

        def worker(i):
            try:
                cl = Client(self.server.port)
                for j in range(200):
                    cl.call("SET", "c%d:%d" % (i, j), j)
                    cl.call("INCR", "shared")
                for j in range(200):
                    if cl.call("GET", "c%d:%d" % (i, j)) != str(j).encode():
                        errors.append("bad value")
                cl.close()
            except Exception as e:  # noqa: BLE001 - report any failure
                errors.append(repr(e))

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(50)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])
        self.assertEqual(self.c.call("GET", "shared"), b"10000")
        self.assertEqual(self.c.call("DBSIZE"), 50 * 200 + 1)

    def test_maxclients(self):
        extra = [socket.create_connection(("127.0.0.1", self.server.port)) for _ in range(299)]
        try:
            # The server is now full (300 including self.c); one more is refused.
            self.assertTrue(wait_until(
                lambda: b"connected_clients:300" in self.c.call("INFO", "clients")))
            over = Client(self.server.port)
            reply = over.read_reply()
            self.assertIsInstance(reply, ReplyError)
            self.assertIn("max number of clients", str(reply))
            over.close()
        finally:
            for s in extra:
                s.close()

    def test_abrupt_disconnect(self):
        s = socket.create_connection(("127.0.0.1", self.server.port))
        s.sendall(b"*3\r\n$3\r\nSET\r\n$1\r\na\r\n$10\r\nonly")  # half a command
        s.close()
        self.assertEqual(self.c.call("PING"), "PONG")


class TimeoutTests(unittest.TestCase):
    def test_idle_timeout(self):
        server = Server("--timeout", "1").start()
        try:
            c = server.client()
            self.assertEqual(c.call("PING"), "PONG")
            time.sleep(1.6)
            with self.assertRaises((ConnectionError, OSError)):
                c.call("PING")
            c.close()
        finally:
            server.cleanup()


if __name__ == "__main__":
    unittest.main()
