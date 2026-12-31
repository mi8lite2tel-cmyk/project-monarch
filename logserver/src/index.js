// Takes logs from the Monarch app and gives them only to who has READ_KEY. README.md has the API,
// public/ the page that shows them.
import html from "../public/index.html";
import css from "../public/page.css";
import page from "../public/page.js";
import problems from "../public/problems.js";

// The page travels inside the Worker: uploading assets apart needs a second kind of token.
const kPage = {
  "/": [html, "text/html"], "/page.css": [css, "text/css"],
  "/page.js": [page, "text/javascript"], "/problems.js": [problems, "text/javascript"],
};
const kPageRules = {
  "content-security-policy": "default-src 'none'; script-src 'self'; style-src 'self'; connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'",
  "x-content-type-options": "nosniff", "referrer-policy": "no-referrer", "cache-control": "no-cache",
};
const kMost = 4 << 20;  // bytes of one log as sent
const kDays = 30;
const kStart = "monarch: build ";  // the first line of each log
const kKinds = ["crash", "problem", "manual"];

const answer = (status, body) => Response.json(body, { status, headers: { "cache-control": "no-store" } });
const refuse = (status, error) => answer(status, { error });

// The body, or null as soon as it is longer than allowed, whatever Content-Length says.
async function bodyOf(request) {
  const parts = [];
  let size = 0;
  for await (const part of request.body ?? []) {
    if ((size += part.length) > kMost) return null;
    parts.push(part);
  }
  const all = new Uint8Array(size);
  let at = 0;
  for (const part of parts) all.set(part, at), at += part.length;
  return all;
}

// The first line. Unpacks no more than it needs: a small body can hide gigabytes.
async function firstLine(bytes, packed) {
  let stream = new Blob([bytes]).stream();
  if (packed) stream = stream.pipeThrough(new DecompressionStream("gzip"));
  const reader = stream.getReader();
  let text = "";
  try {
    while (text.length < 200 && !text.includes("\n")) {
      const { done, value } = await reader.read();
      if (done) break;
      text += new TextDecoder("latin1").decode(value.subarray(0, 200));
    }
  } catch {
    return "";  // not gzip
  } finally {
    reader.cancel().catch(() => {});
  }
  return text.split("\n", 1)[0].slice(0, 200);
}

const mayGoOn = async (request, env, what) => (await env.LIMIT.limit({ key: `${what} ${request.headers.get("cf-connecting-ip") ?? "none"}` })).success;

async function take(request, env) {
  // The address is only a key of the limiter; it is not stored.
  if (!(await mayGoOn(request, env, "send"))) return refuse(429, "too many logs, try again in a minute");
  if (Number(request.headers.get("content-length")) > kMost) return refuse(413, "too long");
  const encoding = request.headers.get("content-encoding") ?? "";
  if (encoding && encoding !== "gzip") return refuse(415, "only gzip or plain text");
  const kind = request.headers.get("x-monarch-kind") ?? "crash";
  if (!kKinds.includes(kind)) return refuse(400, "unknown X-Monarch-Kind");
  const bytes = await bodyOf(request);
  if (!bytes) return refuse(413, "too long");
  const line = await firstLine(bytes, encoding === "gzip");
  if (!line.startsWith(kStart)) return refuse(400, "not a log of Monarch");
  const build = line.slice(kStart.length).replace(/[^\w.+-]/g, "").slice(0, 60);
  const time = new Date().toISOString();
  const id = `${time.replace(/[:.]/g, "-")}-${crypto.randomUUID().slice(0, 8)}`;  // sorts by time
  await env.LOGS.put(id, bytes, { expirationTtl: kDays * 86400, metadata: { time, build, kind, size: bytes.length, packed: encoding === "gzip" } });
  return answer(201, { id });
}

async function same(a, b) {
  const digest = async (s) => new Uint8Array(await crypto.subtle.digest("SHA-256", new TextEncoder().encode(s)));
  const [x, y] = await Promise.all([digest(a), digest(b)]);
  return x.reduce((different, v, i) => different | (v ^ y[i]), 0) === 0;
}

async function allowed(request, env) {
  if ((env.READ_KEY ?? "").length < 20) return false;  // a server without a good key gives nothing out
  return same(request.headers.get("authorization") ?? "", `Bearer ${env.READ_KEY}`);
}

async function list(env, after) {
  const logs = [];
  for (let cursor; ;) {
    const page = await env.LOGS.list({ cursor });
    for (const { name, metadata } of page.keys) if (name > after) logs.push({ id: name, ...metadata });
    if (page.list_complete) return answer(200, { logs });
    cursor = page.cursor;
  }
}

async function give(env, id) {
  const { value, metadata } = await env.LOGS.getWithMetadata(id, "stream");
  if (!value) return refuse(404, "no such log");
  return new Response(metadata?.packed ? value.pipeThrough(new DecompressionStream("gzip")) : value, {
    headers: { "content-type": "text/plain; charset=utf-8", "x-content-type-options": "nosniff", "cache-control": "no-store" },
  });
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const file = Object.hasOwn(kPage, url.pathname) && request.method === "GET" && kPage[url.pathname];
    if (file) return new Response(file[0], { headers: { "content-type": `${file[1]}; charset=utf-8`, ...kPageRules } });
    const match = url.pathname.match(/^\/v1\/logs(?:\/([\w-]{1,80}))?$/);
    if (!match) return refuse(404, "nothing here");
    const id = match[1];
    if (request.method === "POST" && !id) return take(request, env);
    if (request.method !== "GET" && !(request.method === "DELETE" && id)) return refuse(405, "not possible");
    if (!(await allowed(request, env))) return (await mayGoOn(request, env, "guess")) ? refuse(401, "the key is missing or wrong") : refuse(429, "too many wrong keys, try again in a minute");
    if (request.method === "DELETE") return await env.LOGS.delete(id), answer(200, { deleted: id });
    return id ? give(env, id) : list(env, url.searchParams.get("after") ?? "");
  },
};
