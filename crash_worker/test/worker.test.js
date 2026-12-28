import { test } from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import worker from "../src/index.js";
import { ReportLimiter, PER_SENDER, TOTAL, WINDOW_MS } from "../src/limit.js";
import { ALLOWED_FILES, checkBundle, safeText } from "../src/validate.js";

const here = (p) => new URL(p, import.meta.url);
const zip = new Uint8Array(readFileSync(here("sample_report.zip"))); // built by the real app code
const payload = JSON.parse(readFileSync(here("sample_report.json"), "utf8"));
let ipCounter = 0;

function newLimiter() {
  const data = new Map();
  const obj = new ReportLimiter({
    storage: {
      get: async (k) => data.get(k), put: async (k, v) => void data.set(k, structuredClone(v)),
      setAlarm: async () => {}, deleteAll: async () => data.clear(),
    },
  });
  return { obj, data, idFromName: () => "id", get: () => ({ fetch: (u, i) => obj.fetch(new Request(u, i)) }) };
}

async function post({ bytes = zip, meta = payload, raw, headers = {}, env = {}, ip } = {}) {
  const form = new FormData();
  form.append("payload_json", raw ?? JSON.stringify(meta));
  form.append("bundle", new File([bytes], "r.zip"));
  const body = new Uint8Array(await new Response(form).clone().arrayBuffer());
  const boundary = new TextDecoder().decode(body.slice(2, body.indexOf(13)));
  const sent = [];
  const realFetch = globalThis.fetch;
  globalThis.fetch = async (url, init) => (sent.push(JSON.parse(init.body.get("payload_json"))), new Response(null, { status: 204 }));
  try {
    const res = await worker.fetch(
      new Request("https://x/report", {
        method: "POST",
        body,
        headers: {
          "Content-Type": `multipart/form-data; boundary=${boundary}`,
          "Content-Length": String(body.length),
          "X-GTMF-Client": "GTMF-Mod-Manager/1.15.1",
          "CF-Connecting-IP": ip ?? `10.0.0.${++ipCounter}`,
          ...headers,
        },
      }),
      { DISCORD_WEBHOOK_URL: "https://discord.invalid/x", REPORT_LIMITER: newLimiter(), ...env }
    );
    return { status: res.status, body: await res.json(), sent };
  } finally {
    globalThis.fetch = realFetch;
  }
}

function edit(find, replace) {
  const s = Buffer.from(zip).toString("latin1").replaceAll(find, replace);
  return new Uint8Array(Buffer.from(s, "latin1"));
}

test("a real report from the app is accepted and forwarded", async () => {
  assert.equal(checkBundle(zip), null);
  const r = await post();
  assert.equal(r.status, 200);
  assert.equal(r.sent.length, 1);
  assert.deepEqual(r.sent[0].allowed_mentions, { parse: [] });
});

test("bundles our app could not have built are refused", async () => {
  const bad = {
    "renamed to exe": edit("game/crash_info.txt", "game/crash_info.exe"),
    "path escape": edit("game/crash_info.txt", "../../../../abc.txt"),
    "data after zip": new Uint8Array([...zip, 1, 2, 3]),
    "data before zip": new Uint8Array([77, 90, ...zip]),
    "only a signature": new Uint8Array([0x50, 0x4b, 3, 4, ...new Array(100).fill(0)]),
    truncated: zip.slice(0, -30),
  };
  for (const [why, bytes] of Object.entries(bad)) {
    const r = await post({ bytes });
    assert.equal(r.status, 400, why);
    assert.equal(r.sent.length, 0, why);
  }
  // Declared size of the first listed file raised far past the limit
  const bomb = zip.slice();
  const v = new DataView(bomb.buffer);
  v.setUint32(v.getUint32(bomb.length - 6, true) + 24, 0x7fffffff, true);
  assert.equal(checkBundle(bomb), "file too large");
});

test("every single-byte corruption is handled without throwing", () => {
  for (let i = 0; i < zip.length; i++) {
    const c = zip.slice();
    c[i] ^= 0xff;
    checkBundle(c);
  }
});

test("hostile text cannot link, ping, format or overflow the Discord limits", async () => {
  const evil = "[Click](https://evil.example) @everyone <@1> discord.gg/abc \u202egpj.exe\u200b `x` ** ";
  assert.ok(!/https?:\/\/|\u202e|\u200b|discord\.gg/.test(safeText(evil, 500)));
  const long = "[*_`".repeat(500);
  const r = await post({
    meta: {
      ...payload, kind: "__proto__", headline: evil + long, user_note: long, app_version: long, os_version: long,
      timestamp_utc: "garbage", enabled_mods: [null, 5, ...Array(40).fill({ name: long, version: long, load_rank: 1e300 })],
    },
  });
  assert.equal(r.status, 200);
  const embed = r.sent[0].embeds[0];
  for (const f of embed.fields) assert.ok(f.value.length > 0 && f.value.length <= 1024, f.name);
  assert.ok(JSON.stringify(embed).length < 6000);
  assert.ok(!Number.isNaN(Date.parse(embed.timestamp)));
});

test("bad metadata gets a clean refusal", async () => {
  for (const raw of ["null", "[]", "5", "{", JSON.stringify({ ...payload, report_id: "../../x" }), JSON.stringify({ ...payload, report_id: [payload.report_id] })])
    assert.equal((await post({ raw })).status, 400, raw.slice(0, 20));
});

test("size and spam limits", async () => {
  assert.equal((await post({ headers: { "Content-Length": "90000000" } })).status, 413);
  assert.equal((await post({ headers: { "Content-Length": "0" } })).status, 411);
  const blocked = { limit: async () => ({ success: false }) };
  assert.equal((await post({ env: { SENDER_LIMIT: blocked } })).status, 429);

  const env = { REPORT_LIMITER: newLimiter() };
  for (let i = 0; i < 10; i++) await post({ env, raw: "{", ip: "2001:db8:1:2::9" }); // junk does not count
  const codes = [];
  for (let i = 0; i < PER_SENDER + 1; i++) codes.push((await post({ env, ip: `2001:db8:1:2::${i + 1}` })).status); // one IPv6 customer
  assert.deepEqual(codes, [...Array(PER_SENDER).fill(200), 429]);
  for (let i = PER_SENDER; i < TOTAL; i++) assert.equal((await post({ env })).status, 200);
  const over = await post({ env });
  assert.equal(over.status, 429);
  assert.equal(over.sent.length, 0);

  const realNow = Date.now;
  Date.now = () => realNow() + WINDOW_MS + 1;
  try {
    assert.equal((await post({ env })).status, 200);
  } finally {
    Date.now = realNow;
  }
  assert.equal(env.REPORT_LIMITER.data.get("hits").length, 1); // old senders forgotten
});

test("the app, worker and reader agree on the file names", () => {
  const cpp = readFileSync(here("../../src/core/crash_reporter.cpp"), "utf8");
  const reader = readFileSync(here("../../scripts/read_crash_report.py"), "utf8");
  const names = new Set([...cpp.matchAll(/"((?:game|coop|mods)\/[\w.]+)"/g)].map((m) => m[1]));
  assert.ok(names.size >= 13);
  for (const n of names) assert.ok(ALLOWED_FILES.has(n), `worker lacks ${n}`);
  for (const n of ALLOWED_FILES.keys()) assert.ok(reader.includes(`"${n}"`), `reader lacks ${n}`);
});
