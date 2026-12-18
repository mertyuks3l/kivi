// Checks the WebAssembly build: node web/test.js (after web/build.sh).
"use strict";
const path = require("path");
const assert = require("assert");
const K = require("./kivi.js");
const wasm = require("fs").readFileSync(path.join(__dirname, "dist", "kivi.wasm"));
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

(async () => {
  const k = await K.load(wasm);
  k.init();
  const expect = (line, text) => assert.strictEqual(k.run(line).text, text, line);

  // Replies print the way redis-cli prints them.
  expect("PING", "PONG");
  expect('SET "two words" "a\\nb"', "OK");
  expect("GET 'two words'", '"a\\nb"');
  expect("GET missing", "(nil)");
  expect("RPUSH queue job1 job2 job3", "(integer) 3");
  expect("LRANGE queue 0 -1", '1) "job1"\n2) "job2"\n3) "job3"');
  expect("LRANGE nope 0 -1", "(empty array)");
  expect("INCR queue", "(error) WRONGTYPE Operation against a key holding the wrong kind of value");
  expect("SET a", "(error) ERR wrong number of arguments for 'set' command");
  expect("SET bin \"\\x00\\xff\"", "OK");
  expect("GET bin", '"\\x00\\xff"');
  assert.strictEqual(k.run('GET "open').error, "Invalid argument(s)");

  // Pipelined and split input go through the real RESP parser.
  const enc = new TextEncoder(), dec = new TextDecoder();
  assert.strictEqual(k.send(enc.encode("*1\r\n$4\r\nPI")).length, 0);
  assert.strictEqual(dec.decode(k.send(enc.encode("NG\r\nPING\r\n"))), "+PONG\r\n+PONG\r\n");

  // Active expiry runs from the cron.
  for (let i = 0; i < 50; i++) k.run(`SET tmp:${i} v PX 100`);
  await sleep(200);
  for (let i = 0; i < 5; i++) k.cron();
  assert.ok(k.stats().expired >= 50);

  // The table grows by incremental rehashing, one bucket per command.
  const args = ["MSET"];
  for (let i = 0; i < 1030; i++) args.push("key:" + i, String(i));
  k.run(args.join(" "));
  assert.ok(k.stats().rehashidx >= 0, "rehashing after growing past 1024 keys");
  for (let i = 0; i < 3000 && k.stats().rehashidx >= 0; i++) k.run("GET key:1");
  assert.strictEqual(k.stats().rehashidx, -1);

  // SHUTDOWN restarts from the AOF; a fresh instance replays a saved AOF.
  k.run("SET t x EX 1000");
  assert.strictEqual(k.run("SHUTDOWN").flags & 2, 2);
  assert.ok(k.restart() > 0);
  expect("GET key:1029", '"1029"');
  assert.ok(+k.run("TTL t").text.split(" ")[1] > 990);
  const saved = k.aof();
  const k2 = await K.load(wasm);
  assert.ok(k2.init(saved) > 0);
  assert.strictEqual(k2.run("LRANGE queue 0 -1").text, '1) "job1"\n2) "job2"\n3) "job3"');
  k2.run("BGREWRITEAOF");
  assert.strictEqual(k2.stats().rewrites, 1);
  const k3 = await K.load(wasm);
  assert.ok(k3.init(k2.aof()) > 0);
  for (let i = 0; i < 10; i++) k2.cron(); // drop keys that expired before the replay
  assert.strictEqual(k3.run("DBSIZE").text, k2.run("DBSIZE").text);

  // A torn last write is dropped; a log that can't be replayed starts empty.
  const k4 = await K.load(wasm);
  assert.ok(k4.init(saved.slice(0, saved.length - 3)) > 0);
  const k5 = await K.load(wasm);
  assert.strictEqual(k5.init(enc.encode("*1\r\n$3\r\nFOO\r\n")), -1);
  assert.strictEqual(k5.run("DBSIZE").text, "(integer) 0");

  console.log("web: all checks passed");
})().catch((e) => {
  console.error(e);
  process.exit(1);
});
