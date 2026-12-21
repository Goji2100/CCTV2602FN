#pragma once
#include <Arduino.h>

// Firmware identity: keep ZIP, folder, Serial Monitor and Web UI in sync.
#define CCTV_PROJECT_NAME       "CCTV2602FN"
#define CCTV_FIRMWARE_VERSION   "5.6.4"

// ==========================================
// Freenove ESP32-S3 WROOM CAM カメラピン定義
// ==========================================
#define PWDN_GPIO_NUM  -1
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM  15
#define SIOD_GPIO_NUM   4
#define SIOC_GPIO_NUM   5

#define Y9_GPIO_NUM    16
#define Y8_GPIO_NUM    17
#define Y7_GPIO_NUM    18
#define Y6_GPIO_NUM    12
#define Y5_GPIO_NUM    10
#define Y4_GPIO_NUM     8
#define Y3_GPIO_NUM     9
#define Y2_GPIO_NUM    11
#define VSYNC_GPIO_NUM  6
#define HREF_GPIO_NUM   7
#define PCLK_GPIO_NUM  13

// ==========================================
// Freenove ESP32-S3 WROOM オンボード microSD / LED / ボタン定義
// SD_MMC 1-bit: CLK=39, CMD=38, D0=40
// GPIO 2 はオンボードLED（アクティブHIGH）として録画インジケータに使用
// ==========================================
#define SD_LED_PIN        2
#define SD_LED_ACTIVE_LOW 0
#define SD_MMC_CLK_PIN   39
#define SD_MMC_D0_PIN    40
#define SD_MMC_CMD_PIN   38
#define SD_MMC_FREQ      SDMMC_FREQ_HIGHSPEED  // 40MHz (不安定な場合は SDMMC_FREQ_DEFAULT = 20MHz へ)

// Freenove 本体の BOOT ボタンは GPIO0
#define BUTTON_PIN        0

// ==========================================
// ネットワーク・認証設定
// ==========================================
constexpr const char* SETUP_AP_SSID = "ESP32_Cam_Setup";
constexpr const char* SETUP_AP_PASS = "12345678";
constexpr const char* MDNS_HOSTNAME = "esp32-cam";

constexpr const char* WEB_AUTH_USER = "admin";
constexpr const char* WEB_AUTH_PASS = "1234";

// ==========================================
// 防犯カメラ録画設定
// ==========================================

#ifndef CAM_FRAME_SIZE
#define CAM_FRAME_SIZE         FRAMESIZE_QVGA    // 320x240 (起動時のデフォルト解像度)
#endif

#define FILE_DURATION_MS       60*60*1000UL       // 1ファイルの長さ(ms)、デフォルトは10分(600000ms)
#define SD_USAGE_LIMIT_PERCENT 90                 // 使用率90%で古い録画を削除
#define MAX_INDEX_FRAMES       20000              // 10分×25fps=15,000フレーム (+余裕)

#define RING_BUF_SIZE          (6 * 1024 * 1024)  // 6MB PSRAMリングバッファ
