// Structural checks for uploaded report bundles. Anyone can POST to the worker, so nothing here
// trusts the sender. Nothing is decompressed (Workers have a small CPU budget): declared sizes can
// lie, which is why scripts/read_crash_report.py enforces its own limits when opening a report.

const TEXT_LIMIT = 1024 * 1024; // the app caps logs at 256 KB before redaction
const DUMP_LIMIT = 6 * 1024 * 1024 + 1024;
const MAX_TOTAL_BYTES = 12 * 1024 * 1024;

// Every file name any released app version (v1.6.0+) can put in a bundle. When the app learns a new
// one, add it here AND in scripts/read_crash_report.py, and deploy the worker before the app.
export const ALLOWED_FILES = new Map([
  ["summary.json", TEXT_LIMIT],
  ["game/crash_info.txt", TEXT_LIMIT],
  ["game/render_info.log", TEXT_LIMIT],
  ["game/audio_info.log", TEXT_LIMIT],
  ["game/common_engine.log", TEXT_LIMIT],
  ["game/common_engine_crash_latest.log", TEXT_LIMIT],
  ["coop/desync_report.txt", TEXT_LIMIT],
  ["coop/mod_latest.log", TEXT_LIMIT],
  ["coop/mod_menu_latest.log", TEXT_LIMIT],
  ["coop/bridge_latest.log", TEXT_LIMIT],
  ["coop/gtmf_coop.ini", TEXT_LIMIT],
  ["mods/loader.log", TEXT_LIMIT],
  ["mods/gtmf_tactical_qol.log", TEXT_LIMIT],
  ["mods/trench_latest.log", TEXT_LIMIT],
  ["game/minidump.dmp", DUMP_LIMIT],
  ["game/hang_minidump.dmp", DUMP_LIMIT],
]);

/** Returns null when the bundle looks like one our app builds, else a short reason. */
export function checkBundle(bytes) {
  const v = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const eocd = bytes.length - 22; // the app never writes an archive comment
  if (eocd < 0 || v.getUint32(eocd, true) !== 0x06054b50) return "not a plain zip";
  const count = v.getUint16(eocd + 10, true);
  const cdSize = v.getUint32(eocd + 12, true);
  const cdStart = v.getUint32(eocd + 16, true);
  if (v.getUint16(eocd + 20, true) !== 0 || v.getUint32(eocd + 4, true) !== 0 || v.getUint16(eocd + 8, true) !== count)
    return "unsupported zip layout";
  if (count === 0 || count > ALLOWED_FILES.size) return "unexpected file count";
  if (cdStart + cdSize !== eocd) return "unexpected extra data";

  const readName = (off, len) => String.fromCharCode(...bytes.subarray(off, off + len));
  const seen = new Set();
  let total = 0;
  let pos = cdStart;
  let next = 0; // local entries must follow each other from byte 0, leaving nowhere to hide data

  for (let i = 0; i < count; i++) {
    if (pos + 46 > eocd || v.getUint32(pos, true) !== 0x02014b50) return "damaged file list";
    const flags = v.getUint16(pos + 8, true);
    const method = v.getUint16(pos + 10, true);
    const packed = v.getUint32(pos + 20, true);
    const size = v.getUint32(pos + 24, true);
    const nameLen = v.getUint16(pos + 28, true);
    const extraLen = v.getUint16(pos + 30, true);
    const commentLen = v.getUint16(pos + 32, true);
    const local = v.getUint32(pos + 42, true);
    if (nameLen > 64 || pos + 46 + nameLen + extraLen + commentLen > eocd) return "damaged file list";
    const name = readName(pos + 46, nameLen);
    pos += 46 + nameLen + extraLen + commentLen;

    const limit = ALLOWED_FILES.get(name);
    if (limit === undefined) return "unexpected file in bundle";
    if (seen.has(name)) return "duplicate file in bundle";
    seen.add(name);
    if (flags & ~0x0808) return "unsupported zip feature"; // only "sizes follow data" and "UTF-8 name"
    if (method !== 0 && method !== 8) return "unsupported compression";
    total += size;
    if (size > limit || total > MAX_TOTAL_BYTES) return "file too large";
    if (method === 0 && packed !== size) return "damaged file entry";

    if (local !== next || local + 30 > cdStart || v.getUint32(local, true) !== 0x04034b50) return "damaged file entry";
    const localNameLen = v.getUint16(local + 26, true);
    const data = local + 30 + localNameLen + v.getUint16(local + 28, true);
    if (localNameLen !== nameLen || data + packed > cdStart || readName(local + 30, nameLen) !== name ||
        v.getUint16(local + 8, true) !== method || v.getUint16(local + 6, true) !== flags)
      return "damaged file entry";
    next = data + packed;
    if (flags & 0x0008) {
      // Trailing size record: signature, crc, then two 4-byte (or zip64 8-byte) sizes
      if (next + 16 > cdStart || v.getUint32(next, true) !== 0x08074b50) return "damaged file entry";
      const after = (n) => n === cdStart || (n + 4 <= cdStart && v.getUint32(n, true) === 0x04034b50);
      next += after(next + 16) ? 16 : 24;
    }
  }
  if (pos !== eocd || next !== cdStart) return "unexpected extra data";
  if (!seen.has("summary.json")) return "missing summary";
  return null;
}

/**
 * Makes sender-controlled text safe to show in a Discord embed: no links, mentions, formatting,
 * invisible or direction-changing characters. The limit applies to the final escaped text.
 */
export function safeText(value, maxLen) {
  if (typeof value !== "string" && typeof value !== "number") return "";
  const text = String(value)
    .slice(0, maxLen * 4)
    .replace(/[\p{Cc}\p{Cf}\p{Co}\p{Cs}\u2028\u2029]/gu, (c) => (c === "\n" ? "\n" : c === "\t" ? " " : ""))
    .replace(/:\/\//g, "[:]//")
    .replace(/\b(discord)\.(gg|com)/gi, "$1[.]$2")
    .replace(/\n{3,}/g, "\n\n")
    .trim();
  let out = "";
  for (const ch of text) {
    const piece = /[\\`*_~|<>\[\]()#@]/.test(ch) ? `\\${ch}` : ch;
    if (out.length + piece.length > maxLen - 3) return out + "...";
    out += piece;
  }
  return out;
}
