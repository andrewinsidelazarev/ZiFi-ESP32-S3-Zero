#pragma once

// Подмена esp_system.h для сборки на ПК: случайное число для номера запроса DNS.

#include <stdint.h>

#include <random>

inline uint32_t esp_random() {
  static std::random_device device;
  return static_cast<uint32_t>(device());
}
