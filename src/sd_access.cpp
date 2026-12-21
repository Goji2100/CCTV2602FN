#include "sd_access.h"

static SemaphoreHandle_t sdAccessMutex = nullptr;

bool initSdAccessMutex() {
  // Called once during setup(), before recorder/Web tasks start.
  if (sdAccessMutex == nullptr) {
    sdAccessMutex = xSemaphoreCreateRecursiveMutex();
  }
  return sdAccessMutex != nullptr;
}

bool takeSdAccess(uint32_t timeoutMs) {
  if (sdAccessMutex == nullptr) return false;
  const TickType_t ticks = (timeoutMs == portMAX_DELAY)
      ? portMAX_DELAY : pdMS_TO_TICKS(timeoutMs);
  return xSemaphoreTakeRecursive(sdAccessMutex, ticks) == pdTRUE;
}

void giveSdAccess() {
  if (sdAccessMutex != nullptr) xSemaphoreGiveRecursive(sdAccessMutex);
}
