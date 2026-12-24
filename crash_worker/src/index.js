const MAX_BUNDLE_BYTES = 7.5 * 1024 * 1024;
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

function truncate(str, maxLen) {
  const s = String(str || "").trim();
  if (!s) return "";
  return s.length > maxLen ? s.slice(0, maxLen - 3) + "..." : s;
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

export default {
  async fetch(request, env) {
    const url = new URL(request.url);

    if (request.method === "GET" && url.pathname === "/health") {
      return jsonResponse({
        ok: true,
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
    const ipHash = await sha256Hex(rawIp);
    if (!checkRateLimit(ipHash)) {
      return jsonResponse(
        { ok: false, error: "Rate limit reached — please wait a few minutes before sending another report." },
        429
      );
    }

    let form;
    try {
      form = await request.formData();
    } catch {
      return jsonResponse({ ok: false, error: "Invalid multipart form payload." }, 400);
    }

    const payloadRaw = form.get("payload_json");
    const bundle = form.get("bundle");
    if (typeof payloadRaw !== "string" || !(bundle instanceof File)) {
      return jsonResponse({ ok: false, error: "Missing payload_json or bundle." }, 400);
    }

    if (bundle.size <= 4 || bundle.size > MAX_BUNDLE_BYTES) {
      return jsonResponse({ ok: false, error: "Diagnostic bundle is empty or exceeds 7.5 MB." }, 413);
    }

    const zipBytes = new Uint8Array(await bundle.arrayBuffer());
    if (zipBytes[0] !== 0x50 || zipBytes[1] !== 0x4b || zipBytes[2] !== 0x03 || zipBytes[3] !== 0x04) {
      return jsonResponse({ ok: false, error: "Uploaded bundle is not a valid ZIP archive." }, 400);
    }

    let meta;
    try {
      meta = JSON.parse(payloadRaw);
    } catch {
      return jsonResponse({ ok: false, error: "Invalid payload_json." }, 400);
    }

    const reportId = truncate(meta.report_id || "GTMF-UNKNOWN", 40);
    const kind = String(meta.kind || "bug");
    const coopRole = String(meta.coop_role || "");
    const headline = truncate(meta.headline || "No headline", 300);
    const userNote = truncate(meta.user_note || "", 1000);
    const enabledMods = Array.isArray(meta.enabled_mods) ? meta.enabled_mods : [];

    const modLines = enabledMods.slice(0, 15).map((m) => {
      const rank = m.load_rank > 0 ? ` (#${m.load_rank})` : "";
      const ver = m.version ? ` \`${m.version}\`` : "";
      return `• **${truncate(m.name || m.id, 60)}**${ver}${rank}`;
    });
    if (enabledMods.length > 15) {
      modLines.push(`• ...and ${enabledMods.length - 15} more`);
    }

    const fields = [
      { name: "Report ID", value: `\`${reportId}\``, inline: true },
      { name: "Type", value: formatKindLabel(kind, coopRole), inline: true },
      { name: "Summary", value: headline || "—" },
    ];
    if (userNote) {
      fields.push({ name: "Player Note", value: userNote });
    }
    fields.push({
      name: `Enabled Mods (${enabledMods.length})`,
      value: modLines.length > 0 ? truncate(modLines.join("\n"), 1024) : "None (Vanilla)",
    });
    fields.push({
      name: "Environment",
      value: truncate(
        `GTMFMM v${meta.app_version || "?"} • ${meta.os_version || "Windows"} • Auto-Merge: ${
          meta.auto_merge_enabled ? "ON" : "OFF"
        } • Minidump: ${meta.include_minidump ? "Yes" : "No"}`,
        512
      ),
    });

    const discordPayload = {
      username: "GTMF Crash Reporter",
      embeds: [
        {
          title: `${formatKindLabel(kind, coopRole)} — ${reportId}`,
          color: embedColor(kind),
          fields,
          timestamp: meta.timestamp_utc || new Date().toISOString(),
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
  },
};
