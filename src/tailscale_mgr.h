#pragma once

#include "app_config.h"
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <cstdint>
#include <string>

void tailscaleBegin();
void tailscaleLoop();
bool tailscaleIsConnected();
const char* tailscaleStatusShort();
void tailscaleStart();
void tailscaleStop();

// Resolve MagicDNS or 100.64.0.0/10 Tailnet IP, trigger WireGuard handshake,
// and wait until peer tunnel is up. Returns true if target is a Tailscale peer
// (outResolvedIp = "100.x.y.z", outLocalVpnIp = host-order local VPN IP).
bool tailscaleEnsurePeer(const char* hostOrIp, std::string& outResolvedIp,
                         uint32_t& outLocalVpnIp, uint32_t timeoutMs = 10000);

void drawTailscaleScreen(GfxRenderer& r, HalGPIO& gpio);
void handleTailscaleTap(GfxRenderer& r, int x, int y);
void handleTailscaleKey(const KeyEvent& ev);
