/**
 * @file bridge.h
 * @brief Turns accepted UDP commands into spaced BLE writes.
 */

#pragma once

#include "udp_link.h"

void bridgeBegin();
void bridgeLoop();
void bridgeFillTelemetry(Telemetry *pkt);
void bridgeRequestLocalCool();
