#pragma once

// Подмена Arduino.h для сборки src/net_probe.cpp на ПК (tests/test_net_probe.py):
// от Arduino этому исходнику нужны только часы.

#include <stddef.h>
#include <stdint.h>

#include <chrono>
#include <thread>

inline uint32_t millis() {
  using namespace std::chrono;
  static const steady_clock::time_point start = steady_clock::now();
  return static_cast<uint32_t>(
      duration_cast<milliseconds>(steady_clock::now() - start).count());
}

inline void delay(uint32_t ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
