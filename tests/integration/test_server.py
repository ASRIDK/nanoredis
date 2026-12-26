"""End-to-end tests that run the real server and talk to it over TCP."""

import socket
import subprocess
import time
import unittest
from pathlib import Path

from nanoredis_client import Client, ServerError, encode_request

ROOT = Path(__file__).resolve().parents[2]
SERVER = ROOT / "build" / "nanoredis-server"


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class ServerTestCase(unittest.TestCase):
    server_args = []

    def setUp(self):
        self.port = free_port()
        self.proc = subprocess.Popen(
            [str(SERVER), "-p", str(self.port), *self.server_args],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        deadline = time.time() + 5
        while True:
            try:
                self.client = Client(self.port)
                break
            except OSError:
                if time.time() > deadline:
                    raise
                time.sleep(0.02)

    def tearDown(self):
        self.client.close()
        self.proc.terminate()
        self.proc.wait(timeout=5)


class TestStrings(ServerTestCase):
    def test_get_set_del(self):
        c = self.client
        self.assertIsNone(c.call("get", "k"))
        self.assertIsNone(c.call("set", "k", "v"))
        self.assertEqual(c.call("get", "k"), "v")
        self.assertIsNone(c.call("set", "k", "v2"))
        self.assertEqual(c.call("get", "k"), "v2")
        self.assertEqual(c.call("del", "k"), 1)
        self.assertEqual(c.call("del", "k"), 0)
        self.assertIsNone(c.call("get", "k"))

    def test_exists_covers_strings_and_sorted_sets(self):
        c = self.client
        self.assertEqual(c.call("exists", "k"), 0)
        c.call("set", "k", "v")
        c.call("zadd", "z", "1", "m")
        self.assertEqual(c.call("exists", "k"), 1)
        self.assertEqual(c.call("exists", "z"), 1)
        c.call("del", "k")
        self.assertEqual(c.call("exists", "k"), 0)

    def test_dbsize_tracks_inserts_overwrites_and_deletes(self):
        c = self.client
        self.assertEqual(c.call("dbsize"), 0)
        for i in range(50):
            c.call("set", f"key{i}", "v")
        c.call("set", "key0", "again")
        c.call("zadd", "z", "1", "m")
        self.assertEqual(c.call("dbsize"), 51)
        c.call("del", "key1")
        c.call("del", "missing")
        self.assertEqual(c.call("dbsize"), 50)
        self.assertEqual(c.call("dbsize"), len(c.call("keys")))

    def test_dbsize_drops_when_a_key_expires(self):
        c = self.client
        c.call("set", "k", "v")
        c.call("pexpire", "k", "50")
        time.sleep(0.3)
        self.assertEqual(c.call("dbsize"), 0)
        self.assertEqual(c.call("exists", "k"), 0)

    def test_keys_lists_every_key(self):
        for i in range(100):
            self.client.call("set", f"key{i}", str(i))
        self.assertEqual(sorted(self.client.call("keys")), sorted(f"key{i}" for i in range(100)))

    def test_setnx(self):
        c = self.client
        self.assertEqual(c.call("setnx", "k", "first"), 1)
        self.assertEqual(c.call("setnx", "k", "second"), 0)
        self.assertEqual(c.call("get", "k"), "first")
        c.call("zadd", "z", "1", "m")
        self.assertEqual(c.call("setnx", "z", "x"), 0)

    def test_getdel(self):
        c = self.client
        self.assertIsNone(c.call("getdel", "k"))
        c.call("set", "k", "v")
        self.assertEqual(c.call("getdel", "k"), "v")
        self.assertEqual(c.call("exists", "k"), 0)
        self.assertEqual(c.call("dbsize"), 0)
        c.call("zadd", "z", "1", "m")
        err = c.call("getdel", "z")
        self.assertIsInstance(err, ServerError)
        self.assertEqual(err.code, 3)
        self.assertEqual(c.call("exists", "z"), 1)

    def test_rename_moves_value_and_overwrites_destination(self):
        c = self.client
        c.call("set", "a", "1")
        c.call("set", "b", "2")
        self.assertIsNone(c.call("rename", "a", "b"))
        self.assertEqual(c.call("exists", "a"), 0)
        self.assertEqual(c.call("get", "b"), "1")
        self.assertEqual(c.call("dbsize"), 1)

    def test_rename_moves_zsets_and_ttl(self):
        c = self.client
        c.call("zadd", "z", "1", "m")
        c.call("pexpire", "z", "60000")
        c.call("set", "other", "x")
        c.call("rename", "z", "w")
        self.assertEqual(c.call("zscore", "w", "m"), 1.0)
        self.assertGreater(c.call("pttl", "w"), 50000)
        self.assertEqual(c.call("pttl", "z"), -2)

    def test_renamenx_only_renames_when_destination_is_free(self):
        c = self.client
        c.call("set", "a", "1")
        c.call("set", "b", "2")
        self.assertEqual(c.call("renamenx", "a", "b"), 0)
        self.assertEqual(c.call("get", "a"), "1")
        self.assertEqual(c.call("get", "b"), "2")
        self.assertEqual(c.call("renamenx", "a", "a"), 0)
        self.assertEqual(c.call("renamenx", "a", "c"), 1)
        self.assertEqual(c.call("exists", "a"), 0)
        self.assertEqual(c.call("get", "c"), "1")
        c.call("zadd", "z", "1", "m")
        self.assertEqual(c.call("renamenx", "z", "w"), 1)
        self.assertEqual(c.call("type", "w"), "zset")
        self.assertEqual(c.call("dbsize"), 3)

    def test_renamenx_missing_key_is_an_error(self):
        err = self.client.call("renamenx", "missing", "x")
        self.assertIsInstance(err, ServerError)
        self.assertEqual(err.code, 4)

    def test_rename_ttl_follows_key_and_expires_it(self):
        c = self.client
        c.call("psetex", "a", "200", "v")
        c.call("rename", "a", "b")
        time.sleep(0.5)
        self.assertIsNone(c.call("get", "b"))

    def test_rename_errors_and_same_key(self):
        c = self.client
        err = c.call("rename", "missing", "x")
        self.assertIsInstance(err, ServerError)
        self.assertEqual(err.code, 4)
        c.call("set", "k", "v")
        self.assertIsNone(c.call("rename", "k", "k"))
        self.assertEqual(c.call("get", "k"), "v")

    def test_getset(self):
        c = self.client
        self.assertIsNone(c.call("getset", "k", "one"))
        self.assertEqual(c.call("get", "k"), "one")
        self.assertEqual(c.call("getset", "k", "two"), "one")
        self.assertEqual(c.call("get", "k"), "two")
        self.assertEqual(c.call("getset", "k", ""), "two")
        self.assertEqual(c.call("getset", "k", "x"), "")
        self.assertEqual(c.call("dbsize"), 1)

    def test_getset_rejects_non_string_and_keeps_value(self):
        c = self.client
        c.call("zadd", "z", "1", "m")
        err = c.call("getset", "z", "x")
        self.assertIsInstance(err, ServerError)
        self.assertEqual(err.code, 3)
        self.assertEqual(c.call("zscore", "z", "m"), 1.0)
        self.assertEqual(c.call("dbsize"), 1)

    def test_getrange(self):
        c = self.client
        self.assertEqual(c.call("getrange", "missing", "0", "-1"), "")
        c.call("set", "k", "hello world")
        self.assertEqual(c.call("getrange", "k", "0", "4"), "hello")
        self.assertEqual(c.call("getrange", "k", "-5", "-1"), "world")
        self.assertEqual(c.call("getrange", "k", "0", "-1"), "hello world")
        self.assertEqual(c.call("getrange", "k", "6", "100"), "world")
        self.assertEqual(c.call("getrange", "k", "-100", "2"), "hel")
        self.assertEqual(c.call("getrange", "k", "5", "2"), "")
        self.assertEqual(c.call("getrange", "k", "20", "30"), "")
        self.assertEqual(c.call("getrange", "k", "0", "-100"), "")
        c.call("set", "e", "")
        self.assertEqual(c.call("getrange", "e", "0", "-1"), "")

    def test_getrange_errors(self):
        c = self.client
        err = c.call("getrange", "k", "a", "1")
        self.assertIsInstance(err, ServerError)
        c.call("zadd", "z", "1", "m")
        err = c.call("getrange", "z", "0", "1")
        self.assertIsInstance(err, ServerError)
        self.assertEqual(err.code, 3)

    def test_setrange(self):
        c = self.client
        c.call("set", "k", "hello world")
        self.assertEqual(c.call("setrange", "k", "6", "redis"), 11)
        self.assertEqual(c.call("get", "k"), "hello redis")
        self.assertEqual(c.call("setrange", "k", "9", "ISTS!"), 14)
        self.assertEqual(c.call("get", "k"), "hello redISTS!")
        # a missing key is created, zero-padded up to the offset
        self.assertEqual(c.call("setrange", "pad", "3", "ab"), 5)
        self.assertEqual(c.call("get", "pad"), "\0\0\0ab")
        # an empty value never creates the key and reports the current length
        self.assertEqual(c.call("setrange", "none", "10", ""), 0)
        self.assertEqual(c.call("exists", "none"), 0)
        self.assertEqual(c.call("setrange", "k", "100", ""), 14)

    def test_setrange_errors(self):
        c = self.client
        self.assertIsInstance(c.call("setrange", "k", "-1", "x"), ServerError)
        self.assertIsInstance(c.call("setrange", "k", "abc", "x"), ServerError)
        self.assertIsInstance(c.call("setrange", "k", str(512 * 1024 * 1024), "x"), ServerError)
        self.assertEqual(c.call("exists", "k"), 0)
        c.call("zadd", "z", "1", "m")
        err = c.call("setrange", "z", "0", "x")
        self.assertIsInstance(err, ServerError)
        self.assertEqual(err.code, 3)

    def test_type_reports_value_kind(self):
        c = self.client
        self.assertEqual(c.call("type", "missing"), "none")
        c.call("set", "s", "v")
        c.call("zadd", "z", "1", "m")
        self.assertEqual(c.call("type", "s"), "string")
        self.assertEqual(c.call("type", "z"), "zset")
        c.call("del", "s")
        self.assertEqual(c.call("type", "s"), "none")
        self.assertEqual(c.call("type").code, 1)  # wrong arity is an unknown command

    def test_strlen_and_append(self):
        c = self.client
        self.assertEqual(c.call("strlen", "k"), 0)
        self.assertEqual(c.call("append", "k", "hello"), 5)
        self.assertEqual(c.call("append", "k", " world"), 11)
        self.assertEqual(c.call("strlen", "k"), 11)
        self.assertEqual(c.call("get", "k"), "hello world")
        self.assertEqual(c.call("append", "k", ""), 11)

    def test_strlen_and_append_reject_sorted_sets(self):
        c = self.client
        c.call("zadd", "z", "1", "m")
        for args in (("strlen", "z"), ("append", "z", "x")):
            err = c.call(*args)
            self.assertIsInstance(err, ServerError)
            self.assertEqual(err.code, 3)

    def test_incr_decr_and_incrby(self):
        c = self.client
        self.assertEqual(c.call("incr", "n"), 1)
        self.assertEqual(c.call("incr", "n"), 2)
        self.assertEqual(c.call("decr", "n"), 1)
        self.assertEqual(c.call("incrby", "n", "-10"), -9)
        self.assertEqual(c.call("get", "n"), "-9")
        self.assertEqual(c.call("incrby", "fresh", "41"), 41)
        self.assertEqual(c.call("dbsize"), 2)

    def test_decrby(self):
        c = self.client
        self.assertEqual(c.call("decrby", "n", "5"), -5)
        self.assertEqual(c.call("decrby", "n", "-8"), 3)
        self.assertEqual(c.call("get", "n"), "3")
        for args in (("decrby", "n", "x"), ("decrby", "n", "-9223372036854775808")):
            err = c.call(*args)
            self.assertIsInstance(err, ServerError, args)
            self.assertEqual(err.code, 4)
        c.call("set", "small", "-9223372036854775808")
        err = c.call("decrby", "small", "1")
        self.assertIsInstance(err, ServerError)
        self.assertEqual(err.code, 4)

    def test_incr_rejects_bad_values_overflow_and_wrong_types(self):
        c = self.client
        c.call("set", "s", "abc")
        c.call("set", "big", "9223372036854775807")
        c.call("set", "small", "-9223372036854775808")
        c.call("zadd", "z", "1", "m")
        cases = [
            (("incr", "s"), 4), (("incr", "big"), 4), (("decr", "small"), 4),
            (("incrby", "big", "1"), 4), (("incrby", "n", "x"), 4),
            (("incrby", "n", "99999999999999999999"), 4), (("incr", "z"), 3),
        ]
        for args, code in cases:
            err = c.call(*args)
            self.assertIsInstance(err, ServerError, args)
            self.assertEqual(err.code, code, args)
        # failed commands leave the stored values untouched
        self.assertEqual(c.call("get", "big"), "9223372036854775807")
        self.assertEqual(c.call("get", "small"), "-9223372036854775808")
        self.assertEqual(c.call("exists", "n"), 0)

    def test_incrbyfloat(self):
        c = self.client
        self.assertEqual(c.call("incrbyfloat", "f", "1.5"), "1.5")
        self.assertEqual(c.call("incrbyfloat", "f", "-0.25"), "1.25")
        self.assertEqual(c.call("get", "f"), "1.25")
        self.assertEqual(c.call("incrbyfloat", "f", "1e3"), "1001.25")
        # integers stored as strings are valid starting points
        c.call("set", "i", "10")
        self.assertEqual(c.call("incrbyfloat", "i", "0.5"), "10.5")
        # shortest representation that round-trips
        c.call("set", "r", "0.1")
        self.assertEqual(c.call("incrbyfloat", "r", "0.2"), "0.30000000000000004")
        self.assertEqual(c.call("incrbyfloat", "z0", "3"), "3")

    def test_incrbyfloat_rejects_bad_input_and_keeps_values(self):
        c = self.client
        c.call("set", "s", "abc")
        c.call("set", "big", "1.7e308")
        c.call("zadd", "z", "1", "m")
        cases = [
            (("incrbyfloat", "n", "x"), 4), (("incrbyfloat", "n", "inf"), 4),
            (("incrbyfloat", "n", "nan"), 4), (("incrbyfloat", "s", "1"), 4),
            (("incrbyfloat", "big", "1.7e308"), 4), (("incrbyfloat", "z", "1"), 3),
        ]
        for args, code in cases:
            err = c.call(*args)
            self.assertIsInstance(err, ServerError, args)
            self.assertEqual(err.code, code, args)
        self.assertEqual(c.call("get", "s"), "abc")
        self.assertEqual(c.call("get", "big"), "1.7e308")
        self.assertEqual(c.call("exists", "n"), 0)

    def test_unknown_command_is_an_error(self):
        err = self.client.call("nope")
        self.assertIsInstance(err, ServerError)
        self.assertEqual(err.code, 1)

    def test_large_values_round_trip(self):
        value = "x" * (1 << 20)
        self.client.call("set", "big", value)
        self.assertEqual(self.client.call("get", "big"), value)


class TestProtocol(ServerTestCase):
    def test_pipelined_requests_are_answered_in_order(self):
        c = self.client
        batch = b"".join(encode_request(["set", f"k{i}", f"v{i}"]) for i in range(1000))
        batch += b"".join(encode_request(["get", f"k{i}"]) for i in range(1000))
        c.sock.sendall(batch)
        for _ in range(1000):
            self.assertIsNone(c.recv())
        for i in range(1000):
            self.assertEqual(c.recv(), f"v{i}")

    def test_many_concurrent_clients(self):
        clients = [Client(self.port) for _ in range(50)]
        try:
            for i, c in enumerate(clients):
                c.send("set", f"client{i}", str(i))
            for c in clients:
                self.assertIsNone(c.recv())
            for i, c in enumerate(clients):
                self.assertEqual(c.call("get", f"client{i}"), str(i))
        finally:
            for c in clients:
                c.close()

    def test_malformed_request_closes_connection(self):
        c = self.client
        c.sock.sendall(b"\x04\x00\x00\x00\xff\xff\xff\xff")  # nstr far too large
        self.assertEqual(c.sock.recv(1), b"")
        # The server itself must still be healthy.
        with Client(self.port) as other:
            self.assertIsNone(other.call("get", "x"))


class TestSortedSets(ServerTestCase):
    def test_zadd_zscore_zrem(self):
        c = self.client
        self.assertEqual(c.call("zadd", "z", "1.5", "a"), 1)
        self.assertEqual(c.call("zadd", "z", "2.5", "a"), 0)
        self.assertEqual(c.call("zscore", "z", "a"), 2.5)
        self.assertIsNone(c.call("zscore", "z", "missing"))
        self.assertEqual(c.call("zrem", "z", "a"), 1)
        self.assertEqual(c.call("zrem", "z", "a"), 0)

    def test_zincrby_creates_and_updates_members(self):
        c = self.client
        self.assertEqual(c.call("zincrby", "z", "2.5", "a"), 2.5)
        self.assertEqual(c.call("zincrby", "z", "-1", "a"), 1.5)
        self.assertEqual(c.call("zscore", "z", "a"), 1.5)
        self.assertEqual(c.call("zcard", "z"), 1)
        # The tree ordering follows the new score.
        c.call("zadd", "z", "2", "b")
        self.assertEqual(c.call("zrank", "z", "a"), 0)
        c.call("zincrby", "z", "1", "a")
        self.assertEqual(c.call("zrank", "z", "a"), 1)

    def test_zincrby_rejects_bad_input(self):
        c = self.client
        err = c.call("zincrby", "z", "abc", "m")
        self.assertIsInstance(err, ServerError)
        self.assertEqual(err.code, 4)
        c.call("zadd", "z", "inf", "m")
        err = c.call("zincrby", "z", "-inf", "m")
        self.assertIsInstance(err, ServerError)
        self.assertEqual(err.code, 4)
        self.assertEqual(c.call("zscore", "z", "m"), float("inf"))
        c.call("set", "s", "v")
        err = c.call("zincrby", "s", "1", "m")
        self.assertIsInstance(err, ServerError)
        self.assertEqual(err.code, 3)

    def test_zquery_returns_ordered_pages(self):
        c = self.client
        prices = {"bid1": 101.5, "bid2": 100.25, "bid3": 102.0, "bid4": 100.25}
        for name, price in prices.items():
            c.call("zadd", "book", str(price), name)

        everything = c.call("zquery", "book", "-inf", "", "0", "10")
        pairs = list(zip(everything[::2], everything[1::2]))
        self.assertEqual(
            pairs, [("bid2", 100.25), ("bid4", 100.25), ("bid1", 101.5), ("bid3", 102.0)]
        )
        self.assertEqual(c.call("zquery", "book", "101", "", "0", "10"), ["bid1", 101.5, "bid3", 102.0])
        self.assertEqual(c.call("zquery", "book", "100", "", "1", "2"), ["bid4", 100.25, "bid1", 101.5])
        self.assertEqual(c.call("zquery", "book", "200", "", "0", "10"), [])

    def test_zrank_and_zcard(self):
        c = self.client
        for i in range(100):
            c.call("zadd", "z", str(100 - i), f"m{i}")
        self.assertEqual(c.call("zcard", "z"), 100)
        self.assertEqual(c.call("zrank", "z", "m99"), 0)
        self.assertEqual(c.call("zrank", "z", "m0"), 99)

    def test_zpopmin_and_zpopmax_remove_extremes(self):
        c = self.client
        for name, score in (("a", 2.0), ("b", 1.0), ("c", 3.0), ("d", 1.0)):
            c.call("zadd", "z", str(score), name)
        self.assertEqual(c.call("zpopmin", "z"), ["b", 1.0])
        self.assertEqual(c.call("zpopmax", "z"), ["c", 3.0])
        self.assertEqual(c.call("zcard", "z"), 2)
        self.assertEqual(c.call("zpopmin", "z"), ["d", 1.0])
        self.assertEqual(c.call("zpopmax", "z"), ["a", 2.0])
        self.assertEqual(c.call("zpopmin", "z"), [])
        self.assertEqual(c.call("zpopmax", "z"), [])

    def test_zpop_infinite_scores_missing_key_and_wrong_type(self):
        c = self.client
        c.call("zadd", "z", "-inf", "low")
        c.call("zadd", "z", "inf", "high")
        c.call("zadd", "z", "0", "mid")
        self.assertEqual(c.call("zpopmin", "z"), ["low", float("-inf")])
        self.assertEqual(c.call("zpopmax", "z"), ["high", float("inf")])
        self.assertEqual(c.call("zpopmin", "nokey"), [])
        c.call("set", "s", "v")
        self.assertEqual(c.call("zpopmax", "s").code, 3)

    def test_zcount(self):
        c = self.client
        for i in range(20):
            c.call("zadd", "z", str(i), f"m{i}")
        self.assertEqual(c.call("zcount", "z", "5", "9"), 5)
        self.assertEqual(c.call("zcount", "z", "5.5", "9.5"), 4)
        self.assertEqual(c.call("zcount", "z", "-inf", "inf"), 20)
        self.assertEqual(c.call("zcount", "z", "-inf", "0"), 1)
        self.assertEqual(c.call("zcount", "z", "19", "inf"), 1)
        self.assertEqual(c.call("zcount", "z", "9", "5"), 0)
        self.assertEqual(c.call("zcount", "z", "100", "200"), 0)
        c.call("zadd", "z", "5", "other")  # ties on score are all counted
        self.assertEqual(c.call("zcount", "z", "5", "5"), 2)

    def test_zcount_missing_key_wrong_type_and_bad_bounds(self):
        c = self.client
        self.assertEqual(c.call("zcount", "nokey", "0", "10"), 0)
        c.call("set", "s", "v")
        self.assertEqual(c.call("zcount", "s", "0", "10").code, 3)
        c.call("zadd", "z", "1", "a")
        self.assertEqual(c.call("zcount", "z", "x", "10").code, 4)

    def test_zremrangebyscore(self):
        c = self.client
        for i in range(20):
            c.call("zadd", "z", str(i), f"m{i}")
        self.assertEqual(c.call("zremrangebyscore", "z", "5", "9"), 5)
        self.assertEqual(c.call("zcard", "z"), 15)
        self.assertIsNone(c.call("zscore", "z", "m7"))
        self.assertEqual(c.call("zscore", "z", "m4"), 4.0)
        self.assertEqual(c.call("zscore", "z", "m10"), 10.0)
        # fractional bounds, inverted bounds and ranges with no members
        self.assertEqual(c.call("zremrangebyscore", "z", "10.5", "12.5"), 2)
        self.assertEqual(c.call("zremrangebyscore", "z", "9", "5"), 0)
        self.assertEqual(c.call("zremrangebyscore", "z", "100", "200"), 0)
        # ties on score are all removed
        c.call("zadd", "z", "0", "other")
        self.assertEqual(c.call("zremrangebyscore", "z", "0", "0"), 2)
        self.assertEqual(c.call("zremrangebyscore", "z", "-inf", "inf"), 12)
        self.assertEqual(c.call("zcard", "z"), 0)

    def test_zremrangebyrank(self):
        c = self.client
        for i in range(10):
            c.call("zadd", "z", str(i), f"m{i}")
        self.assertEqual(c.call("zremrangebyrank", "z", "2", "4"), 3)
        self.assertEqual(c.call("zcard", "z"), 7)
        self.assertIsNone(c.call("zscore", "z", "m3"))
        self.assertEqual(c.call("zscore", "z", "m5"), 5.0)
        self.assertEqual(c.call("zrank", "z", "m5"), 2)
        # negative ranks count from the highest member
        self.assertEqual(c.call("zremrangebyrank", "z", "-2", "-1"), 2)
        self.assertIsNone(c.call("zscore", "z", "m9"))
        self.assertEqual(c.call("zscore", "z", "m7"), 7.0)
        # out-of-range ends are clamped; empty or inverted ranges remove nothing
        self.assertEqual(c.call("zremrangebyrank", "z", "-100", "0"), 1)
        self.assertEqual(c.call("zremrangebyrank", "z", "3", "1"), 0)
        self.assertEqual(c.call("zremrangebyrank", "z", "50", "60"), 0)
        self.assertEqual(c.call("zremrangebyrank", "z", "0", "100"), 4)
        self.assertEqual(c.call("zcard", "z"), 0)
        self.assertEqual(c.call("zremrangebyrank", "missing", "0", "-1"), 0)

    def test_zremrangebyrank_errors(self):
        c = self.client
        c.call("set", "s", "v")
        self.assertEqual(c.call("zremrangebyrank", "s", "0", "1").code, 3)
        self.assertEqual(c.call("zremrangebyrank", "z", "a", "1").code, 4)
        self.assertEqual(c.call("zremrangebyrank", "z", "0").code, 1)

    def test_zremrangebyscore_large_set_keeps_tree_consistent(self):
        c = self.client
        for i in range(2000):
            c.call("zadd", "z", str(i), f"m{i}")
        self.assertEqual(c.call("zremrangebyscore", "z", "250", "1749"), 1500)
        self.assertEqual(c.call("zcard", "z"), 500)
        self.assertEqual(c.call("zrank", "z", "m1750"), 250)
        self.assertEqual(c.call("zpopmin", "z"), ["m0", 0.0])
        self.assertEqual(c.call("zpopmax", "z"), ["m1999", 1999.0])

    def test_zremrangebyscore_missing_key_wrong_type_and_bad_bounds(self):
        c = self.client
        self.assertEqual(c.call("zremrangebyscore", "nokey", "0", "10"), 0)
        c.call("set", "s", "v")
        self.assertEqual(c.call("zremrangebyscore", "s", "0", "10").code, 3)
        c.call("zadd", "z", "1", "a")
        self.assertEqual(c.call("zremrangebyscore", "z", "x", "10").code, 4)
        self.assertEqual(c.call("zcard", "z"), 1)

    def test_zrevrank(self):
        c = self.client
        for i in range(100):
            c.call("zadd", "z", str(100 - i), f"m{i}")
        self.assertEqual(c.call("zrevrank", "z", "m99"), 99)
        self.assertEqual(c.call("zrevrank", "z", "m0"), 0)
        for member in ("m0", "m17", "m99"):
            self.assertEqual(
                c.call("zrank", "z", member) + c.call("zrevrank", "z", member), 99
            )
        self.assertIsNone(c.call("zrevrank", "z", "missing"))
        self.assertIsNone(c.call("zrevrank", "nokey", "m"))
        c.call("set", "s", "v")
        self.assertEqual(c.call("zrevrank", "s", "m").code, 3)
        self.assertEqual(c.call("keys").count("nokey"), 0)

    def test_deleting_a_large_sorted_set(self):
        c = self.client
        for i in range(5000):
            c.send("zadd", "big", str(i), f"m{i}")
        for _ in range(5000):
            c.recv()
        self.assertEqual(c.call("zcard", "big"), 5000)
        self.assertEqual(c.call("del", "big"), 1)
        self.assertEqual(c.call("zcard", "big"), 0)
        self.assertEqual(c.call("keys"), [])

    def test_type_errors(self):
        c = self.client
        c.call("set", "s", "v")
        self.assertEqual(c.call("zadd", "s", "1", "a").code, 3)
        c.call("zadd", "z", "1", "a")
        self.assertEqual(c.call("get", "z").code, 3)
        self.assertEqual(c.call("zadd", "z", "nan", "a").code, 4)
        self.assertEqual(c.call("zquery", "z", "1", "", "x", "1").code, 4)


class TestEdgeCases(ServerTestCase):
    def test_wrong_argument_count_is_an_unknown_command(self):
        c = self.client
        for args in (("get",), ("set", "k"), ("del",), ("zcard", "z", "x"), ("keys", "x")):
            self.assertEqual(c.call(*args).code, 1, args)

    def test_sorted_set_commands_on_a_missing_key(self):
        c = self.client
        self.assertEqual(c.call("zcard", "nokey"), 0)
        self.assertIsNone(c.call("zrank", "nokey", "m"))
        self.assertIsNone(c.call("zscore", "nokey", "m"))
        self.assertEqual(c.call("zrem", "nokey", "m"), 0)
        self.assertEqual(c.call("zquery", "nokey", "0", "", "0", "10"), [])
        self.assertEqual(c.call("keys"), [])  # reads must not create the key

    def test_pexpire_on_missing_key_and_bad_argument(self):
        c = self.client
        self.assertEqual(c.call("pexpire", "nokey", "100"), 0)
        self.assertEqual(c.call("pexpire", "nokey", "abc").code, 4)
        self.assertEqual(c.call("pttl", "nokey"), -2)

    def test_zquery_with_zero_or_negative_offset_and_limit(self):
        c = self.client
        c.call("zadd", "z", "1", "a")
        self.assertEqual(c.call("zquery", "z", "0", "", "0", "0"), [])
        self.assertEqual(c.call("zquery", "z", "0", "", "0", "-5"), [])
        self.assertEqual(c.call("zquery", "z", "0", "", "-1", "10"), [])

    def test_infinite_scores_sort_at_the_extremes(self):
        c = self.client
        c.call("zadd", "z", "1", "mid")
        c.call("zadd", "z", "inf", "top")
        c.call("zadd", "z", "-inf", "bottom")
        self.assertEqual(
            c.call("zquery", "z", "-inf", "", "0", "10"),
            ["bottom", float("-inf"), "mid", 1.0, "top", float("inf")],
        )
        self.assertEqual(c.call("zrank", "z", "top"), 2)
        self.assertEqual(c.call("zadd", "z", "abc", "x").code, 4)


class TestExpiration(ServerTestCase):
    def test_setex_sets_value_and_ttl(self):
        c = self.client
        self.assertIsNone(c.call("setex", "k", "100", "v"))
        self.assertEqual(c.call("get", "k"), "v")
        self.assertIn(c.call("ttl", "k"), (99, 100))
        # overwriting replaces the value and resets the TTL
        c.call("setex", "k", "500", "w")
        self.assertEqual(c.call("get", "k"), "w")
        self.assertGreater(c.call("ttl", "k"), 400)

    def test_setex_key_expires(self):
        c = self.client
        c.call("setex", "k", "1", "v")
        time.sleep(1.3)
        self.assertIsNone(c.call("get", "k"))

    def test_setex_rejects_bad_arguments_and_wrong_type(self):
        c = self.client
        self.assertEqual(c.call("setex", "k", "x", "v").code, 4)
        self.assertEqual(c.call("setex", "k", "0", "v").code, 4)
        self.assertEqual(c.call("setex", "k", "-5", "v").code, 4)
        self.assertEqual(c.call("setex", "k", "99999999999999999", "v").code, 4)
        self.assertIsNone(c.call("get", "k"))
        c.call("zadd", "z", "1", "a")
        self.assertEqual(c.call("setex", "z", "10", "v").code, 3)

    def test_psetex_sets_value_and_millisecond_ttl(self):
        c = self.client
        self.assertIsNone(c.call("psetex", "k", "60000", "v"))
        self.assertEqual(c.call("get", "k"), "v")
        self.assertGreater(c.call("pttl", "k"), 50000)
        self.assertLessEqual(c.call("pttl", "k"), 60000)

    def test_psetex_key_expires(self):
        c = self.client
        c.call("psetex", "k", "200", "v")
        time.sleep(0.5)
        self.assertIsNone(c.call("get", "k"))

    def test_psetex_rejects_bad_arguments_and_wrong_type(self):
        c = self.client
        self.assertEqual(c.call("psetex", "k", "x", "v").code, 4)
        self.assertEqual(c.call("psetex", "k", "0", "v").code, 4)
        self.assertEqual(c.call("psetex", "k", "-1", "v").code, 4)
        self.assertIsNone(c.call("get", "k"))
        c.call("zadd", "z", "1", "a")
        self.assertEqual(c.call("psetex", "z", "10", "v").code, 3)

    def test_persist_removes_ttl(self):
        c = self.client
        self.assertEqual(c.call("persist", "missing"), 0)
        c.call("set", "k", "v")
        self.assertEqual(c.call("persist", "k"), 0)  # no TTL to remove
        c.call("pexpire", "k", "5000")
        self.assertEqual(c.call("persist", "k"), 1)
        self.assertEqual(c.call("pttl", "k"), -1)
        self.assertEqual(c.call("persist", "k"), 0)
        self.assertEqual(c.call("get", "k"), "v")

    def test_expiretime(self):
        import time

        c = self.client
        self.assertEqual(c.call("expiretime", "missing"), -2)
        self.assertEqual(c.call("pexpiretime", "missing"), -2)
        c.call("set", "k", "v")
        self.assertEqual(c.call("expiretime", "k"), -1)
        self.assertEqual(c.call("pexpiretime", "k"), -1)
        before = int(time.time() * 1000)
        c.call("pexpire", "k", "60000")
        after = int(time.time() * 1000)
        ms = c.call("pexpiretime", "k")
        self.assertGreaterEqual(ms, before + 60000 - 50)
        self.assertLessEqual(ms, after + 60000 + 50)
        self.assertAlmostEqual(c.call("expiretime", "k"), ms // 1000, delta=1)
        c.call("persist", "k")
        self.assertEqual(c.call("pexpiretime", "k"), -1)

    def test_expire_and_ttl(self):
        c = self.client
        self.assertEqual(c.call("ttl", "missing"), -2)
        c.call("set", "k", "v")
        self.assertEqual(c.call("ttl", "k"), -1)
        self.assertEqual(c.call("expire", "k", "100"), 1)
        self.assertIn(c.call("ttl", "k"), (99, 100))
        self.assertEqual(c.call("expire", "k", "-1"), 1)  # clears the TTL
        self.assertEqual(c.call("ttl", "k"), -1)
        self.assertEqual(c.call("get", "k"), "v")

    def test_expire_on_missing_key_and_bad_argument(self):
        c = self.client
        self.assertEqual(c.call("expire", "nokey", "10"), 0)
        self.assertEqual(c.call("expire", "nokey", "abc").code, 4)
        c.call("set", "k", "v")
        self.assertEqual(c.call("expire", "k", "9223372036854775807").code, 4)
        self.assertEqual(c.call("ttl", "k"), -1)

    def test_expire_removes_the_key(self):
        c = self.client
        c.call("set", "k", "v")
        c.call("expire", "k", "1")
        time.sleep(1.4)
        self.assertEqual(c.call("exists", "k"), 0)

    def test_pttl_reports_missing_and_persistent_keys(self):
        c = self.client
        self.assertEqual(c.call("pttl", "missing"), -2)
        c.call("set", "k", "v")
        self.assertEqual(c.call("pttl", "k"), -1)
        self.assertEqual(c.call("pexpire", "missing", "100"), 0)

    def test_key_expires_after_ttl(self):
        c = self.client
        c.call("set", "k", "v")
        self.assertEqual(c.call("pexpire", "k", "200"), 1)
        ttl = c.call("pttl", "k")
        self.assertTrue(0 < ttl <= 200)
        time.sleep(0.4)
        self.assertIsNone(c.call("get", "k"))
        self.assertEqual(c.call("pttl", "k"), -2)

    def test_negative_ttl_makes_key_persistent(self):
        c = self.client
        c.call("set", "k", "v")
        c.call("pexpire", "k", "200")
        c.call("pexpire", "k", "-1")
        self.assertEqual(c.call("pttl", "k"), -1)
        time.sleep(0.3)
        self.assertEqual(c.call("get", "k"), "v")

    def test_many_keys_expire(self):
        c = self.client
        for i in range(3000):
            c.send("set", f"k{i}", "v")
            c.send("pexpire", f"k{i}", str(50 + i % 100))
        for _ in range(6000):
            c.recv()
        time.sleep(0.5)
        self.assertEqual(c.call("keys"), [])

    def test_deleting_a_key_with_ttl_is_safe(self):
        c = self.client
        c.call("zadd", "z", "1", "a")
        c.call("pexpire", "z", "100")
        self.assertEqual(c.call("del", "z"), 1)
        time.sleep(0.2)
        self.assertEqual(c.call("keys"), [])


class TestIdleTimeout(ServerTestCase):
    server_args = ["-t", "300"]

    def test_idle_connection_is_closed(self):
        time.sleep(0.6)
        self.client.sock.settimeout(2)
        self.assertEqual(self.client.sock.recv(1), b"")

    def test_active_connection_is_kept_alive(self):
        for _ in range(6):
            time.sleep(0.1)
            self.assertIsNone(self.client.call("get", "k"))


if __name__ == "__main__":
    unittest.main()
