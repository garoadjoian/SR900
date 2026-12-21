/**
 * @file board.cpp
 * @brief Debounced button and WS2812 LED for the AtomS3 Lite.
 */

#include "board.h"

#include <Arduino.h>

#include "config.h"

namespace {

/** @brief Debounced button level. True while held. */
bool g_stablePressed = false;
/** @brief Last raw sample, used to detect a bounce. */
bool g_lastRawPressed = false;
/** @brief A press is waiting to be taken by @ref boardButtonPressed. */
bool g_pressEvent = false;
/** @brief millis() of the last raw level change. */
uint32_t g_lastChangeMs = 0;

}  // namespace

/** @brief Configure the button pull-up and light the LED. */
void boardBegin() {
  pinMode(ATOMS3_BUTTON_PIN, INPUT_PULLUP);
  g_lastRawPressed = digitalRead(ATOMS3_BUTTON_PIN) == LOW;
  g_stablePressed = g_lastRawPressed;
  g_lastChangeMs = millis();
  boardSetLed(0, 0, 8);
}

/**
 * @brief Write one RGB sample to the WS2812.
 * @param r Red.
 * @param g Green.
 * @param b Blue.
 */
void boardSetLed(uint8_t r, uint8_t g, uint8_t b) {
  // AtomS3 Lite RGB is a single WS2812 on GPIO35.
  rgbLedWrite(ATOMS3_RGB_PIN, r, g, b);
}

/**
 * @brief Consume one debounced press.
 * @return True only on the call that takes the event.
 */
bool boardButtonPressed() {
  if (!g_pressEvent) {
    return false;
  }
  g_pressEvent = false;
  return true;
}

/** @brief Debounce the button. A stable press sets one event. */
void boardPollButton() {
  const bool rawPressed = digitalRead(ATOMS3_BUTTON_PIN) == LOW;
  const uint32_t now = millis();
  if (rawPressed != g_lastRawPressed) {
    g_lastRawPressed = rawPressed;
    g_lastChangeMs = now;
  }
  if ((now - g_lastChangeMs) >= 30 && rawPressed != g_stablePressed) {
    g_stablePressed = rawPressed;
    if (g_stablePressed) {
      g_pressEvent = true;
    }
  }
}
