import { checkBundle, safeText } from "./validate.js";

const VERSION = 2;
const MAX_BUNDLE_BYTES = 7.5 * 1024 * 1024;
const MAX_REQUEST_BYTES = 8 * 1024 * 1024;
const MAX_PAYLOAD_CHARS = 256 * 1024;
const REPORT_ID = /^GTMF-\d{8}-[0-9A-F]{6}$/;
const KINDS = ["crash", "hang", "coop_desync", "bug"];
const RATE_WINDOW_MS = 10 * 60 * 1000;
const RATE_MAX_REQUESTS = 5;

const rateBuckets = new Map();

function jsonResponse(data, status = 200) {
  return new Response(JSON.stringify(data), {
    status,
    headers: { "Content-Type": "application/json; charset=utf-8" },
  });
}

async function sha256Hex(text) {
  const buf = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(text));
  return [...new Uint8Array(buf)].map((b) => b.toString(16).padStart(2, "0")).join("");
}

function checkRateLimit(key) {
  const now = Date.now();
  if (rateBuckets.size > 500) {
    for (const [k, v] of rateBuckets) {
      if (now - v.start > RATE_WINDOW_MS) rateBuckets.delete(k);
    }
  }
  const cur = rateBuckets.get(key);
  if (!cur || now - cur.start > RATE_WINDOW_MS) {
    rateBuckets.set(key, { start: now, count: 1 });
    return true;
  }
  if (cur.count >= RATE_MAX_REQUESTS) return false;
  cur.count += 1;
  return true;
}

// One IPv6 customer usually controls a whole /64, so count that as a single sender.
function senderKey(ip) {
  if (!ip.includes(":")) return ip;
  const [head, tail] = ip.split("::");
  const left = head ? head.split(":") : [];
  const right = tail ? tail.split(":") : [];
  const groups = tail === undefined ? left : [...left, ...Array(Math.max(0, 8 - left.length - right.length)).fill("0"), ...right];
  return groups.slice(0, 4).map((g) => g.replace(/^0+(?=.)/, "").toLowerCase()).join(":");
}

async function underLimit(limiter, key) {
  if (!limiter) return true; // binding missing (e.g. pasted into the dashboard): the in-memory limit still applies
  return (await limiter.limit({ key })).success;
}

function formatKindLabel(kind, coopRole) {
  const kindMap = {
    crash: "Game Crash",
    hang: "Game Freeze / Hang",
    coop_desync: "Co-op Desync",
    bug: "Manual Bug Report",
  };
  const roleMap = {
    host: "Co-op Host",
    client: "Co-op Client",
    singleplayer: "Single-Player",
  };
  const k = kindMap[kind] || "Bug Report";
  const r = roleMap[coopRole] || "";
  return r ? `${k} (${r})` : k;
}

function embedColor(kind) {
  if (kind === "crash" || kind === "hang") return 0xe05252;
  if (kind === "coop_desync") return 0xe6a23c;
  return 0x4b9cd3;
}

async function handle(request, env) {
  const url = new URL(request.url);

  if (request.method === "GET" && url.pathname === "/health") {
    return jsonResponse({
      ok: true,
      version: VERSION,
      discord_configured: Boolean(env.DISCORD_WEBHOOK_URL),
    });
  }

  if (request.method !== "POST" || url.pathname !== "/report") {
    return jsonResponse({ ok: false, error: "Not found." }, 404);
  }

  if (!env.DISCORD_WEBHOOK_URL) {
    return jsonResponse(
      {
        ok: false,
        error: "Crash report inbox is not configured yet. Please use 'Save .zip Locally' instead.",
      },
      503
    );
  }

  const clientHeader = request.headers.get("X-GTMF-Client") || "";
  if (!clientHeader.startsWith("GTMF-Mod-Manager/")) {
    return jsonResponse({ ok: false, error: "Unsupported client." }, 403);
  }

  // Rate-limit using a one-way SHA-256 hash of the caller IP (never logged or forwarded).
  const rawIp = request.headers.get("CF-Connecting-IP") || "unknown";
  const ipHash = await sha256Hex(senderKey(rawIp));
  if (
    !checkRateLimit(ipHash) ||
    !(await underLimit(env.SENDER_LIMIT, ipHash)) ||
    !(await underLimit(env.TOTAL_LIMIT, "all"))
  ) {
    return jsonResponse(
      { ok: false, error: "Rate limit reached — please wait a few minutes before sending another report." },
      429
    );
  }

  // Refuse oversized uploads before reading them. The app always sends a length.
  const length = Number(request.headers.get("Content-Length") || 0);
  if (!(length > 0)) return jsonResponse({ ok: false, error: "Missing content length." }, 411);
  if (length > MAX_REQUEST_BYTES) {
    return jsonResponse({ ok: false, error: "Diagnostic bundle is empty or exceeds 7.5 MB." }, 413);
  }

  let form;
  try {
    form = await request.formData();
  } catch {
    return jsonResponse({ ok: false, error: "Invalid multipart form payload." }, 400);
  }

  const payloadRaw = form.get("payload_json");
  const bundle = form.get("bundle");
  if (typeof payloadRaw !== "string" || !(bundle instanceof File) || payloadRaw.length > MAX_PAYLOAD_CHARS) {
    return jsonResponse({ ok: false, error: "Missing payload_json or bundle." }, 400);
  }

  if (bundle.size <= 4 || bundle.size > MAX_BUNDLE_BYTES) {
    return jsonResponse({ ok: false, error: "Diagnostic bundle is empty or exceeds 7.5 MB." }, 413);
  }

  const zipBytes = new Uint8Array(await bundle.arrayBuffer());
  const problem = checkBundle(zipBytes);
  if (problem) {
    return jsonResponse({ ok: false, error: `Report bundle was refused (${problem}).` }, 400);
  }

  let meta;
  try {
    meta = JSON.parse(payloadRaw);
  } catch {
    return jsonResponse({ ok: false, error: "Invalid payload_json." }, 400);
  }

  if (!meta || typeof meta !== "object" || typeof meta.report_id !== "string" || !REPORT_ID.test(meta.report_id)) {
    return jsonResponse({ ok: false, error: "Invalid payload_json." }, 400);
  }

  // Everything in `meta` is sender-controlled: only show it through safeText().
  const reportId = meta.report_id;
  const kind = KINDS.includes(meta.kind) ? meta.kind : "bug";
  const coopRole = String(meta.coop_role || "");
  const headline = safeText(meta.headline, 600) || "No headline";
  const userNote = safeText(meta.user_note, 1024);
  const enabledMods = Array.isArray(meta.enabled_mods) ? meta.enabled_mods : [];

  const modLines = enabledMods.slice(0, 12).map((m) => {
    const rank = Number.isInteger(m?.load_rank) && m.load_rank > 0 ? ` (#${m.load_rank})` : "";
    const ver = safeText(m?.version, 20);
    return `• **${safeText(m?.name || m?.id, 45) || "?"}**${ver ? ` ${ver}` : ""}${rank}`;
  });
  if (enabledMods.length > 12) {
    modLines.push(`• ...and ${enabledMods.length - 12} more`);
  }

  const fields = [
    { name: "Report ID", value: `\`${reportId}\``, inline: true },
    { name: "Type", value: formatKindLabel(kind, coopRole), inline: true },
    { name: "Summary", value: headline },
  ];
  if (userNote) {
    fields.push({ name: "Player Note", value: userNote });
  }
  fields.push({
    name: `Enabled Mods (${enabledMods.length})`,
    value: modLines.length > 0 ? modLines.join("\n") : "None (Vanilla)",
  });
  fields.push({
    name: "Environment",
    value: `GTMFMM v${safeText(meta.app_version, 20) || "?"} • ${safeText(meta.os_version, 80) || "Windows"} • Auto-Merge: ${
      meta.auto_merge_enabled ? "ON" : "OFF"
    } • Minidump: ${meta.include_minidump ? "Yes" : "No"}`,
  });

  const discordPayload = {
    username: "GTMF Crash Reporter",
    allowed_mentions: { parse: [] },
    embeds: [
      {
        title: `${formatKindLabel(kind, coopRole)} — ${reportId}`,
        color: embedColor(kind),
        fields,
        footer: { text: "Unverified sender. Open the zip only with scripts/read_crash_report.py." },
        timestamp: new Date().toISOString(),
      },
    ],
  };

  const forward = new FormData();
  forward.append("payload_json", JSON.stringify(discordPayload));
  forward.append(
    "files[0]",
    new Blob([zipBytes], { type: "application/zip" }),
    `gtmf_report_${reportId}.zip`
  );

  const discordResp = await fetch(env.DISCORD_WEBHOOK_URL, {
    method: "POST",
    body: forward,
  });

  if (!discordResp.ok) {
    return jsonResponse(
      { ok: false, error: `Discord rejected the report (HTTP ${discordResp.status}).` },
      502
    );
  }

  return jsonResponse({ ok: true, report_id: reportId });
}

export default {
  async fetch(request, env) {
    try {
      return await handle(request, env);
    } catch {
      return jsonResponse({ ok: false, error: "Could not process this report." }, 500);
    }
  },
};
