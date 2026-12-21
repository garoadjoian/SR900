/**
 * @file board.h
 * @brief AtomS3 Lite button and RGB LED.
 */

#pragma once

#include <stdint.h>

void boardBegin();
void boardSetLed(uint8_t r, uint8_t g, uint8_t b);
bool boardButtonPressed();
void boardPollButton();
