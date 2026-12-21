#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// Application-wide recursive lock for every SD/FATFS operation.
bool initSdAccessMutex();
bool takeSdAccess(uint32_t timeoutMs = portMAX_DELAY);
void giveSdAccess();

class SdAccessGuard {
 public:
  explicit SdAccessGuard(uint32_t timeoutMs = portMAX_DELAY)
      : locked_(takeSdAccess(timeoutMs)) {}
  ~SdAccessGuard() { if (locked_) giveSdAccess(); }
  bool locked() const { return locked_; }
  SdAccessGuard(const SdAccessGuard &) = delete;
  SdAccessGuard &operator=(const SdAccessGuard &) = delete;
 private:
  bool locked_;
};
