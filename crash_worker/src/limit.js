export const WINDOW_MS = 10 * 60 * 1000;
export const PER_SENDER = 5;
export const TOTAL = 40;

// One shared instance counts every report about to be posted, so the limit is exact. It remembers
// only accepted reports (at most TOTAL), as a keyed hash of the sender, and forgets them after the window.
export class ReportLimiter {
  constructor(ctx) {
    this.storage = ctx.storage;
  }

  async fetch(request) {
    const sender = await request.text();
    const now = Date.now();
    const hits = ((await this.storage.get("hits")) || []).filter((h) => now - h.t < WINDOW_MS);
    const mine = hits.filter((h) => h.s === sender).length;
    if (mine >= PER_SENDER || hits.length >= TOTAL) return new Response(null, { status: 429 });
    hits.push({ s: sender, t: now });
    await this.storage.put("hits", hits);
    await this.storage.setAlarm(now + WINDOW_MS);
    return new Response(null, { status: 204 });
  }

  async alarm() {
    await this.storage.deleteAll();
  }
}
