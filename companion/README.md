# Prodigy Sticky Companion Bridge

Headless Chromium-to-E-Ink streaming bridge for **Prodigy Sticky**.
Run this on any PC, Mac, Raspberry Pi, or Linux server inside your Tailscale tailnet so Prodigy Sticky can open modern JS web applications (Web AI Chat servers, Open WebUI, ChatGPT, Claude, Gemini, Tailscale Admin) with full BLE keyboard typing and touch navigation.

## Quick Start (Python)

```bash
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
playwright install chromium

# Point PRODIGY_START_URL to your Web AI Chat server
PRODIGY_START_URL="http://100.64.0.1:3000" PRODIGY_PORT=8765 python server.py
```

## Quick Start (Docker)

```bash
docker build -t prodigy-companion .
docker run -d --name prodigy-companion -p 8765:8765 \
  -e PRODIGY_START_URL="http://100.64.0.1:3000" \
  prodigy-companion
```

Then on **Prodigy Sticky**, open **Settings → Companion Server URL** and set `http://<your-tailscale-ip>:8765`.
