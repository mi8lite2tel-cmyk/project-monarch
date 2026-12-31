import assert from "node:assert/strict";
import { after, before, test } from "node:test";
import { gzipSync } from "node:zlib";
import { createTestHarness } from "wrangler";

const key = "test-key-that-is-long-enough";
const log = "monarch: build 78 6a4e458\nthe game ended\n";
const start = (READ_KEY) => createTestHarness({ workers: [{ configPath: new URL("../wrangler.jsonc", import.meta.url), secrets: { READ_KEY } }] });
let server, phone = 0;
const ask = (path, init = {}) => server.fetch(path, init);
const read = (path, init = {}) => ask(path, { ...init, headers: { authorization: `Bearer ${key}` } });
const send = (body, headers = {}) => ask("/v1/logs", { method: "POST", body, headers: { "cf-connecting-ip": `10.0.0.${++phone}`, ...headers } });

before(async () => { server = start(key); await server.listen(); });
after(() => server.close());

test("a log comes back as it was sent, plain and packed", async () => {
  for (const [body, headers] of [[log, {}], [gzipSync(log), { "content-encoding": "gzip", "x-monarch-kind": "manual" }]]) {
    const sent = await send(body, headers);
    assert.equal(sent.status, 201);
    const { id } = await sent.json();
    assert.equal(await (await read(`/v1/logs/${id}`)).text(), log);
    const { logs } = await (await read("/v1/logs")).json();
    const entry = logs.find((l) => l.id === id);
    assert.equal(entry.build, "786a4e458");
    assert.equal(entry.kind, headers["x-monarch-kind"] ?? "crash");
    assert.ok(!JSON.stringify(entry).includes("10.0.0."));
    const later = await (await read(`/v1/logs?after=${id}`)).json();
    assert.ok(!later.logs.some((l) => l.id <= id));
  }
});

test("only the key reads and deletes", async () => {
  const { id } = await (await send(log)).json();
  for (const headers of [{}, { authorization: "Bearer wrong" }]) {
    assert.equal((await ask("/v1/logs", { headers })).status, 401);
    assert.equal((await ask(`/v1/logs/${id}`, { headers })).status, 401);
    assert.equal((await ask(`/v1/logs/${id}`, { method: "DELETE", headers })).status, 401);
  }
  assert.equal((await read(`/v1/logs/${id}`, { method: "DELETE" })).status, 200);
  assert.equal((await read(`/v1/logs/${id}`)).status, 404);
});

test("a server without a good key gives nothing out", async () => {
  const open = start("");
  try {
    await open.listen();
    assert.equal((await open.fetch("/v1/logs", { headers: { authorization: "Bearer " } })).status, 401);
  } finally { await open.close(); }
});

test("what is not a log is refused", async () => {
  assert.equal((await send("hello")).status, 400);
  assert.equal((await send("")).status, 400);
  assert.equal((await send(log, { "content-encoding": "gzip" })).status, 400);
  assert.equal((await send(log, { "content-encoding": "br" })).status, 415);
  assert.equal((await send(log, { "x-monarch-kind": "other" })).status, 400);
  assert.equal((await send(log + "x".repeat(4 << 20))).status, 413);
  assert.equal((await ask("/other")).status, 404);
  assert.equal((await ask("/v1/logs", { method: "PUT", body: log })).status, 405);
});

test("one phone cannot flood the server", async () => {
  const codes = [];
  for (let i = 0; i < 12; i++) codes.push((await send(log, { "cf-connecting-ip": "10.1.1.1" })).status);
  assert.deepEqual(codes, [...Array(10).fill(201), 429, 429]);
});

test("nobody can guess the key fast", async () => {
  const guess = async (word) => (await ask("/v1/logs", { headers: { authorization: `Bearer ${word}`, "cf-connecting-ip": "10.2.2.2" } })).status;
  const codes = [];
  for (let i = 0; i < 12; i++) codes.push(await guess("wrong"));
  assert.deepEqual(codes, [...Array(10).fill(401), 429, 429]);
  assert.equal(await guess(key), 200);
});

test("the page comes with its rules", async () => {
  const page = await ask("/");
  assert.equal(page.status, 200);
  for (const [path, start] of [["/page.js", "import {"], ["/problems.js", "// Finds"], ["/page.css", ":root"]]) assert.ok((await (await ask(path)).text()).startsWith(start), path);
  assert.match(page.headers.get("content-security-policy"), /default-src 'none'/);
  assert.equal((await send(log, { "x-monarch-kind": "problem" })).status, 201);
});
