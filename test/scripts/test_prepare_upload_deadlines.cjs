const assert = require("node:assert/strict");
const { webcrypto } = require("node:crypto");
const { readFileSync } = require("node:fs");
const { createServer } = require("node:http");
const { join } = require("node:path");
const { test } = require("node:test");
const vm = require("node:vm");

const portal = readFileSync(join(__dirname, "../../web/pages/files.js"), "utf8");
const prepare = portal.slice(portal.indexOf("async function prepareUploadedEpub("), portal.indexOf("async function uploadFile()"));

async function run(replies) {
  const requests = [];
  const deadlineHits = [];
  let state;
  let serverError;
  const server = createServer(async (req, res) => {
    try {
      let body = "";
      for await (const chunk of req) body += chunk;
      if (req.method === "POST") assert.equal(new URLSearchParams(body).get("path"), "/Books/One.epub");
      const index = requests.length;
      requests.push([req.method, req.url]);
      const [method, status] = replies[index];
      assert.equal(req.method, method);
      if (status === "cancel-now") {
        state.currentPreparation.cancel();
      } else if (status === "hang-headers") {
        // Keep the connection open without a response until fetch aborts.
      } else if (status === "hang-body") {
        res.writeHead(200, { "Content-Type": "application/json" });
        res.write('{"status":');
      } else if (status === "missing") {
        res.writeHead(404).end();
      } else {
        res.writeHead(200, { "Content-Type": "application/json" }).end(JSON.stringify({ status }));
      }
    } catch (error) {
      serverError = error;
      res.destroy();
    }
  });
  await new Promise(resolve => server.listen(0, "127.0.0.1", resolve));
  const base = `http://127.0.0.1:${server.address().port}`;
  state = {
    AbortController, URLSearchParams, crypto: webcrypto, clearTimeout, currentPreparation: null,
    setTimeout(callback, delay) {
      assert.ok(delay === 5000 || delay === 250);
      return setTimeout(() => {
        if (delay === 5000) deadlineHits.push(requests.at(-1)[0]);
        callback();
      }, delay === 5000 ? 500 : 5);
    },
    fetch(url, options) {
      if (options.method === "GET") assert.equal(options.cache, "no-store");
      if (options.method === "DELETE") assert.equal(options.keepalive, true);
      return fetch(base + url, options);
    },
  };
  vm.runInNewContext(prepare, state);
  try {
    const result = await state.prepareUploadedEpub("/Books/One.epub");
    if (serverError) throw serverError;
    assert.equal(state.currentPreparation, null);
    assert.deepEqual(requests.map(([method]) => method), replies.map(([method]) => method));
    assert.match(requests[0][1], /^\/api\/prepare-uploaded-epub\?id=[a-f0-9]{16}$/);
    assert.equal(new Set(requests.map(([, url]) => url)).size, 1);
    return { result, deadlineHits };
  } finally {
    server.closeAllConnections();
    await new Promise(resolve => server.close(resolve));
  }
}

test("Cancel reaches the reader before the stalled POST deadline", { timeout: 5000 }, async () => {
  const outcome = await run([["POST", "cancel-now"], ["DELETE", "cancelling"], ["GET", "cancelled"]]);
  assert.deepEqual(outcome, { result: "cancelled", deadlineHits: [] });
});

test("timed-out POST body reconciles an early DELETE that misses the job", { timeout: 5000 }, async () => {
  const outcome = await run([["POST", "hang-body"], ["DELETE", "missing"], ["GET", "preparing"],
                             ["DELETE", "cancelling"], ["GET", "cancelled"]]);
  assert.deepEqual(outcome, { result: "cancelled", deadlineHits: ["POST"] });
});

test("a stalled GET is retried and a ready result releases the queue", { timeout: 5000 }, async () => {
  const outcome = await run([["POST", "queued"], ["GET", "hang-headers"], ["GET", "ready"]]);
  assert.deepEqual(outcome, { result: "ready", deadlineHits: ["GET"] });
});

test("three stalled GETs trigger cancellation and a terminal check", { timeout: 5000 }, async () => {
  const outcome = await run([["POST", "queued"], ["GET", "hang-headers"], ["GET", "hang-body"],
                             ["GET", "hang-headers"], ["DELETE", "cancelling"], ["GET", "cancelled"]]);
  assert.deepEqual(outcome, { result: "cancelled", deadlineHits: ["GET", "GET", "GET"] });
});

test("a timed-out DELETE still checks for a terminal status", { timeout: 5000 }, async () => {
  const outcome = await run([["POST", "cancel-now"], ["DELETE", "hang-body"], ["GET", "ready"]]);
  assert.deepEqual(outcome, { result: "ready", deadlineHits: ["DELETE"] });
});

test("terminal DELETE result needs no status poll", { timeout: 5000 }, async () => {
  for (const status of ["ready", "failed"]) {
    const outcome = await run([["POST", "cancel-now"], ["DELETE", status]]);
    assert.deepEqual(outcome, { result: status, deadlineHits: [] });
  }
});

test("a stalled start and missing job are never treated as safe to resume", { timeout: 5000 }, async () => {
  const missing = [["DELETE", "missing"], ["GET", "missing"]];
  const outcome = await run([["POST", "hang-headers"], ...missing, ...missing, ...missing]);
  assert.deepEqual(outcome, { result: "unconfirmed", deadlineHits: ["POST"] });
});
