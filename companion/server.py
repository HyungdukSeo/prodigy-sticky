#!/usr/bin/env python3
"""
Prodigy Sticky Companion Bridge — Remote Chromium-to-E-Ink Streaming Server.

Runs on any machine in your Tailnet (or LAN) so Prodigy Sticky (ESP32-S3) can
browse modern JS web apps (Web AI Chat servers, Open WebUI, ChatGPT, Claude,
Gemini, Tailscale admin/login pages) with full BLE keyboard & touch input.

Protocol (simple HTTP so ESP32-S3 needs zero complex state):
  GET  /health                     -> {"ok": true, "url": "...", "title": "..."}
  POST /navigate   {"url": "..."}  -> navigate to URL
  POST /action     {"type": "click|scroll|type|key|back|forward|reload|resize", ...}
  GET  /frame?w=800&h=480&dither=1 -> raw 1-bit packed E-Ink bitmap (w*h/8 bytes, MSB-first, 1=white, 0=black)
                                      Response headers include X-Page-Title and X-Page-URL.
"""

import asyncio
import io
import os
from contextlib import asynccontextmanager
from typing import Optional

from fastapi import FastAPI, Query, Response
from pydantic import BaseModel
from PIL import Image, ImageOps
from playwright.async_api import async_playwright, Browser, Page

DEFAULT_URL = os.environ.get("PRODIGY_START_URL", "https://duckduckgo.com/lite")
DEFAULT_W = int(os.environ.get("PRODIGY_WIDTH", "800"))
DEFAULT_H = int(os.environ.get("PRODIGY_HEIGHT", "480"))
PORT = int(os.environ.get("PRODIGY_PORT", "8765"))
BIND_HOST = os.environ.get("PRODIGY_HOST", "0.0.0.0")
AUTH_TOKEN = os.environ.get("PRODIGY_TOKEN", "")

playwright_ctx = None
browser: Optional[Browser] = None
page: Optional[Page] = None
page_lock = asyncio.Lock()


@asynccontextmanager
async def lifespan(app: FastAPI):
    global playwright_ctx, browser, page
    playwright_ctx = await async_playwright().start()
    browser = await playwright_ctx.chromium.launch(
        headless=True,
        args=["--no-sandbox", "--disable-dev-shm-usage"],
    )
    context = await browser.new_context(
        viewport={"width": DEFAULT_W, "height": DEFAULT_H},
        device_scale_factor=1,
    )
    page = await context.new_page()
    try:
        await page.goto(DEFAULT_URL, wait_until="domcontentloaded", timeout=15000)
    except Exception:
        pass
    yield
    if browser:
        await browser.close()
    if playwright_ctx:
        await playwright_ctx.stop()


app = FastAPI(title="Prodigy Sticky Companion Bridge", lifespan=lifespan)


class NavigateReq(BaseModel):
    url: str


class ActionReq(BaseModel):
    type: str  # click | scroll | type | key | back | forward | reload | resize
    x: int = 0
    y: int = 0
    dy: int = 0
    text: str = ""
    key: str = ""
    w: int = DEFAULT_W
    h: int = DEFAULT_H


def image_to_eink_1bit(png_bytes: bytes, w: int, h: int, dither: bool = True) -> bytes:
    """Convert PNG screenshot to 1-bit MSB-first packed bitmap (1=white, 0=black)."""
    img = Image.open(io.BytesIO(png_bytes)).convert("L")
    if img.size != (w, h):
        img = img.resize((w, h), Image.Resampling.LANCZOS)
    # Boost contrast slightly for crisp E-Ink text readability
    img = ImageOps.autocontrast(img, cutoff=1)
    if dither:
        bw = img.convert("1", dither=Image.Dither.FLOYDSTEINBERG)
    else:
        bw = img.point(lambda p: 255 if p > 155 else 0, mode="1")
    return bw.tobytes()


@app.get("/health")
async def health():
    async with page_lock:
        title = ""
        url = ""
        if page:
            try:
                title = await page.title()
                url = page.url
            except Exception:
                pass
        return {"ok": True, "title": title, "url": url}


@app.post("/navigate")
async def navigate(req: NavigateReq):
    url = req.url.strip()
    if url and "://" not in url:
        url = "https://" + url
    async with page_lock:
        assert page is not None
        try:
            await page.goto(url, wait_until="domcontentloaded", timeout=20000)
            await asyncio.sleep(0.3)
        except Exception as e:
            return {"ok": False, "error": str(e), "url": page.url}
        return {"ok": True, "url": page.url, "title": await page.title()}


@app.post("/action")
async def action(req: ActionReq):
    async with page_lock:
        assert page is not None
        try:
            if req.type == "click":
                if req.w >= 200 and req.h >= 200:
                    vp = page.viewport_size
                    if not vp or vp["width"] != req.w or vp["height"] != req.h:
                        await page.set_viewport_size({"width": req.w, "height": req.h})
                        await asyncio.sleep(0.1)
                await page.mouse.click(req.x, req.y)
                await asyncio.sleep(0.2)
            elif req.type == "scroll":
                await page.mouse.wheel(0, req.dy)
                await asyncio.sleep(0.15)
            elif req.type == "type":
                if req.text:
                    await page.keyboard.insert_text(req.text)
            elif req.type == "key":
                if req.key:
                    await page.keyboard.press(req.key)
                    await asyncio.sleep(0.15)
            elif req.type == "back":
                await page.go_back(wait_until="domcontentloaded", timeout=10000)
            elif req.type == "forward":
                await page.go_forward(wait_until="domcontentloaded", timeout=10000)
            elif req.type == "reload":
                await page.reload(wait_until="domcontentloaded", timeout=15000)
            elif req.type == "resize":
                await page.set_viewport_size({"width": max(200, req.w), "height": max(200, req.h)})
            return {"ok": True, "url": page.url, "title": await page.title()}
        except Exception as e:
            return {"ok": False, "error": str(e)}


@app.get("/frame")
async def frame(
    w: int = Query(DEFAULT_W, ge=200, le=800),
    h: int = Query(DEFAULT_H, ge=200, le=800),
    dither: int = Query(1, ge=0, le=1),
):
    async with page_lock:
        assert page is not None
        vp = page.viewport_size
        if not vp or vp["width"] != w or vp["height"] != h:
            await page.set_viewport_size({"width": w, "height": h})
            await asyncio.sleep(0.15)
        png = await page.screenshot(type="png")
        raw = image_to_eink_1bit(png, w, h, dither=(dither != 0))
        title = ""
        try:
            title = (await page.title()).encode("ascii", "ignore").decode("ascii")[:80]
        except Exception:
            pass
        url = page.url.encode("ascii", "ignore").decode("ascii")[:200]
        return Response(
            content=raw,
            media_type="application/octet-stream",
            headers={
                "X-Page-Title": title,
                "X-Page-URL": url,
                "X-Frame-Width": str(w),
                "X-Frame-Height": str(h),
            },
        )


if __name__ == "__main__":
    import uvicorn

    uvicorn.run(app, host=BIND_HOST, port=PORT)
