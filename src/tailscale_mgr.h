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
void tailscaleNotifyWifiOff();

// Select or clear Tailscale Exit Node (peerIpStr = "100.x.y.z" or "" to disable)
void tailscaleSetExitNode(const char* peerIpStr);
bool tailscaleHasExitNode();
std::string tailscaleGetExitNodeIp();

// Resolve MagicDNS / 100.64.0.0/10 Tailnet peer OR route via active Exit Node.
// Returns true if traffic should be bound to outWgIfName ("wg0") + outLocalVpnIp.
bool tailscaleEnsurePeer(const char* hostOrIp, std::string& outResolvedIp,
                         uint32_t& outLocalVpnIp, std::string& outWgIfName,
                         uint32_t timeoutMs = 10000);

void drawTailscaleScreen(GfxRenderer& r, HalGPIO& gpio);
void handleTailscaleTap(GfxRenderer& r, int x, int y);
void handleTailscaleKey(const KeyEvent& ev);
