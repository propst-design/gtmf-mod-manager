# GTMF Crash Report Receiver (Cloudflare Worker)

Receives opt-in, privacy-scrubbed diagnostic `.zip` bundles from **GTMF Mod Manager** and posts a formatted summary + `.zip` attachment to a private Discord channel via webhook.

## Setup (Discord Webhook Secret)

1. In your private Discord server, open **Channel Settings → Integrations → Webhooks → New Webhook** and copy the Webhook URL.
2. In the Cloudflare Dashboard, open **Workers & Pages → `gtmf-crash-reports` → Settings → Variables and Secrets → Add → Secret**.
3. Name it **`DISCORD_WEBHOOK_URL`** and paste your Discord Webhook URL.

## Verify

Open `https://gtmf-crash-reports.jacobt666.workers.dev/health` — it should return:

```json
{"ok":true,"discord_configured":true}
```
