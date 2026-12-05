#pragma once
#include <Arduino.h>

// ===== LED outputs (EDIT to match your PCB) =====
constexpr uint8_t kNumOutputs = 8;
constexpr uint8_t kDataPins[kNumOutputs] = {36, 37, 38, 39, 40, 41, 14, 15}; 

// ===== Status LEDs (flip if inverted by transistor) =====
constexpr bool LED_ACTIVE_LOW = false;
constexpr uint8_t PIN_LED_STATUS = 33;
constexpr uint8_t PIN_LED_DMX    = 34;
constexpr uint8_t PIN_LED_POLL   = 35;

inline void ledInit() {
  pinMode(PIN_LED_STATUS, OUTPUT);
  pinMode(PIN_LED_DMX,    OUTPUT);
  pinMode(PIN_LED_POLL,   OUTPUT);
}

inline void ledWrite(uint8_t pin, bool on) {
  digitalWrite(pin, LED_ACTIVE_LOW ? !on : on);
}

// ===== Recovery button (fitted on hw v2.32; pin is unconnected on v2.3) =====
// Button shorts the pin to GND when pressed. INPUT_PULLUP means an absent button
// (v2.3) simply reads "not pressed", so one firmware serves both boards.
constexpr uint8_t PIN_BUTTON = 32;
constexpr bool BUTTON_ACTIVE_LOW = true;

inline void buttonInit() {
  pinMode(PIN_BUTTON, BUTTON_ACTIVE_LOW ? INPUT_PULLUP : INPUT_PULLDOWN);
}

inline bool buttonPressed() {
  const bool level = digitalRead(PIN_BUTTON);
  return BUTTON_ACTIVE_LOW ? !level : level;
}

// ===== DIP SWITCH: directly on GPIO =====
// Pins are listed left to right. Bit order is the same for every group: the LEFTMOST switch
// of a group is its LSB, the rightmost its MSB.
//   DIP 1-4 = node IP offset  (DIP1=+1, DIP2=+2, DIP3=+4, DIP4=+8)
//   DIP 5-6 = run mode        (DIP5=bit0, DIP6=bit1)
//   DIP 7-8 = universes/out   (DIP7=bit0, DIP8=bit1; UPO = value + 1)
constexpr uint8_t kDipPins[8] = {
  8, 7, 6, 5, 4, 3, 2, 1 
};

// If DIP "ON" shorts to GND, keep true to enable INPUT_PULLUP and invert reads.
constexpr bool DIP_PULLUP     = true;
constexpr bool DIP_ACTIVE_LOW = true;

inline void dipInit() {
  for (uint8_t i = 0; i < 8; ++i) {
    pinMode(kDipPins[i], DIP_PULLUP ? INPUT_PULLUP : INPUT);
  }
}

// Read once (at boot). No debounce needed since it’s static.
inline uint8_t readDip8() {
  uint8_t v = 0;
  for (uint8_t i = 0; i < 8; ++i) {
    uint8_t b = (uint8_t)digitalRead(kDipPins[i]);   // 1 = HIGH, 0 = LOW
    if (DIP_ACTIVE_LOW) b = !b;                      // normalize so "ON" = 1
    v |= (b & 0x01) << i;                            // DIP1 -> bit0 ... DIP8 -> bit7
  }
  return v;
}
