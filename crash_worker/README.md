# GTMF Crash Report Receiver (Cloudflare Worker)

Receives opt-in, privacy-scrubbed diagnostic `.zip` bundles from **GTMF Mod Manager** and posts a formatted summary + `.zip` attachment to a private Discord channel via webhook.

## Setup (Discord Webhook Secret)

1. In your private Discord server, open **Channel Settings → Integrations → Webhooks → New Webhook** and copy the Webhook URL.
2. In the Cloudflare Dashboard, open **Workers & Pages → `gtmf-crash-reports` → Settings → Variables and Secrets → Add → Secret**.
3. Name it **`DISCORD_WEBHOOK_URL`** and paste your Discord Webhook URL.

## Deploy

From this folder, once logged in with `npx wrangler login`:

```
npx wrangler deploy
```

This also sets up the shared spam limit (5 reports per sender and 40 in total per 10 minutes, see `src/limit.js`). The webhook secret is kept.

## Safety

Anyone can send a report, so the worker accepts only the exact file names and sizes the app produces, strips links and formatting from text shown in Discord, and limits how often reports arrive. It does not unpack files, so still open reports only with:

```
python -I scripts/read_crash_report.py REPORT.zip
```

Tests: `npm test`. When the app adds a file to its reports, update `src/validate.js` and `scripts/read_crash_report.py`, and deploy the worker before releasing the app.

## Verify

Open `https://gtmf-crash-reports.jacobt666.workers.dev/health` — it should return:

```json
{"ok":true,"version":3,"discord_configured":true}
```
