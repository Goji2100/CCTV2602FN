#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <time.h>
#include "esp_camera.h"

#include "config.h"
#include "sd_recorder.h"
#include "web_server.h"

// 診断用：カメラ取得タスクを安全な位置で一時停止する。
volatile bool cameraPauseRequested = false;
volatile bool cameraIsPaused = false;

void startSetupApMode() {
  isApSetupMode = true;
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(SETUP_AP_SSID, SETUP_AP_PASS);
  IPAddress ip = WiFi.softAPIP();
  Serial.printf("Setup AP Started -> SSID: %s / PASS: %s / IP: http://%s\n",
                SETUP_AP_SSID, SETUP_AP_PASS, ip.toString().c_str());
}

void initNetwork() {
  Preferences p;
  p.begin("cam_wifi", true);
  savedSsid = p.getString("ssid", "");
  savedPass = p.getString("pass", "");
  p.end();

  if (savedSsid.length() > 0) {
    Serial.printf("Connecting to Home Wi-Fi: %s ...\n", savedSsid.c_str());
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(savedSsid.c_str(), savedPass.c_str());

    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - t0 < 15000)) {
      delay(10);
    }
    Serial.println();

    if (WiFi.status() == WL_CONNECTED) {
      isApSetupMode = false;
      configTzTime("JST-9", "ntp.nict.jp", "pool.ntp.org", "time.google.com");
      struct tm ntpTime;
      const uint32_t ntpWaitStart = millis();
      while (!getLocalTime(&ntpTime, 100) && millis() - ntpWaitStart < 12000UL) {
        delay(100);
      }
      if (getLocalTime(&ntpTime, 20)) {
        Serial.printf("NTP synchronized: %04d-%02d-%02d %02d:%02d:%02d JST\n",
                      ntpTime.tm_year + 1900, ntpTime.tm_mon + 1, ntpTime.tm_mday,
                      ntpTime.tm_hour, ntpTime.tm_min, ntpTime.tm_sec);
      } else {
        Serial.println("WARNING: NTP sync timeout; timestamp filenames unavailable until sync");
      }
      MDNS.begin(MDNS_HOSTNAME);
      Serial.printf("Wi-Fi Connected! IP: %s (http://%s.local)\n",
                    WiFi.localIP().toString().c_str(), MDNS_HOSTNAME);
    } else {
      Serial.println("Wi-Fi Connect Timeout -> Fallback to Setup AP Mode");
      startSetupApMode();
    }
  } else {
    Serial.println("No Wi-Fi configured -> Starting Setup AP Mode");
    startSetupApMode();
  }

  setupWebRoutes();
}


// Web画面からの解像度動的切替 ('Q'=QVGA, 'H'=HVGA, 'V'=VGA)
bool applyCameraResolution(char resCode) {
  framesize_t fs = FRAMESIZE_HVGA;
  int quality = 12;
  if (resCode == 'Q') {
    fs = FRAMESIZE_QVGA;
    quality = 10;
  } else if (resCode == 'H') {
    fs = FRAMESIZE_HVGA;
    quality = 12;
  } else if (resCode == 'V') {
    fs = FRAMESIZE_VGA;
    quality = 14;
  } else {
    return false;
  }

  // カメラ取得タスクを安全に一時停止してセンサー設定を更新
  cameraPauseRequested = true;
  const uint32_t waitStart = millis();
  while (!cameraIsPaused && (millis() - waitStart < 1000)) {
    delay(5);
  }

  bool ok = false;
  sensor_t *s = esp_camera_sensor_get();
  if (s != nullptr) {
    if (s->set_framesize(s, fs) == 0 && s->set_quality(s, quality) == 0) {
      setRecordingResolution(resCode);
      ok = true;
      Serial.printf("Resolution changed to %c (%ux%u, q=%d)\n",
                    resCode, (unsigned)currentVideoWidth, (unsigned)currentVideoHeight, quality);
    }
  }

  cameraPauseRequested = false;
  return ok;
}

bool initCamera() {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0       = Y2_GPIO_NUM;
  config.pin_d1       = Y3_GPIO_NUM;
  config.pin_d2       = Y4_GPIO_NUM;
  config.pin_d3       = Y5_GPIO_NUM;
  config.pin_d4       = Y6_GPIO_NUM;
  config.pin_d5       = Y7_GPIO_NUM;
  config.pin_d6       = Y8_GPIO_NUM;
  config.pin_d7       = Y9_GPIO_NUM;
  config.pin_xclk     = XCLK_GPIO_NUM;
  config.pin_pclk     = PCLK_GPIO_NUM;
  config.pin_vsync    = VSYNC_GPIO_NUM;
  config.pin_href     = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn     = PWDN_GPIO_NUM;
  config.pin_reset    = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size   = CAM_FRAME_SIZE;
  if (CAM_FRAME_SIZE == FRAMESIZE_QVGA) {
    config.jpeg_quality = 10;
  } else if (CAM_FRAME_SIZE == FRAMESIZE_HVGA) {
    config.jpeg_quality = 12;
  } else {
    config.jpeg_quality = 14;
  }
  config.fb_count     = 3;
  config.fb_location  = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
  config.grab_mode    = CAMERA_GRAB_LATEST;

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed: 0x%x (PSRAM: %s, free PSRAM: %u bytes)\n",
                  err, psramFound() ? "YES" : "NO", (unsigned)ESP.getFreePsram());
    return false;
  }

  sensor_t * s = esp_camera_sensor_get();
  if (s != nullptr) {
    s->set_exposure_ctrl(s, 1);
    s->set_gain_ctrl(s, 1);
    s->set_gainceiling(s, (gainceiling_t)6);
    s->set_aec2(s, 1);
  }
  return true;
}

static void cameraCaptureTask(void *param) {
  for (;;) {
    if (cameraPauseRequested) {
      cameraIsPaused = true;
      Serial.println("CAMERA CAPTURE PAUSED (diagnostic)");
      while (cameraPauseRequested) {
        vTaskDelay(pdMS_TO_TICKS(10));
      }
      cameraIsPaused = false;
      Serial.println("CAMERA CAPTURE RESUMED (diagnostic)");
    }

    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }

    const uint32_t now = millis();

    if (isRecording) {
      if (!pushToRing(CMD_WRITE_FRAME, fb->buf, fb->len)) {
        static uint32_t lastDropLog = 0;
        if (now - lastDropLog > 3000) {
          Serial.println("WARNING: recording ring buffer full; frame dropped");
          lastDropLog = now;
        }
      }
      if (now - recSegmentStartMs >= FILE_DURATION_MS) {
        if (pushToRing(CMD_ROTATE_FILE, nullptr, 0)) {
          recSegmentStartMs = now;
        }
      }
    }

    updateLiveFrameCache(fb->buf, fb->len);
    esp_camera_fb_return(fb);
  }
}

static bool startCameraCaptureTask() {
  BaseType_t ok = xTaskCreatePinnedToCore(
    cameraCaptureTask, "cameraCapture", 8192, nullptr, 2, nullptr, 1);
  if (ok != pdPASS) {
    Serial.println("Camera capture task creation failed");
    return false;
  }
  return true;
}

void setup() {
  Serial.begin(115200);
  const uint32_t serialWaitStart = millis();
  while (!Serial && (millis() - serialWaitStart < 5000)) {
    delay(10);
  }
  delay(300);
  Serial.printf("\n%s Version: %s\n", CCTV_PROJECT_NAME, CCTV_FIRMWARE_VERSION);
  Serial.printf("Chip Temp (boot): %.1f C\n", temperatureRead());
  pinMode(BUTTON_PIN, INPUT_PULLUP);

  // オンボードLED(GPIO 2, アクティブHIGH)を録画インジケータに使用
  pinMode(SD_LED_PIN, OUTPUT);
  digitalWrite(SD_LED_PIN, SD_LED_ACTIVE_LOW ? HIGH : LOW); // 初期状態は消灯

  // 1. オンボードmicroSDをSD_MMC 1-bit方式でマウント
  sdInitialized = initSDCard();
  if (sdInitialized) {
    updateFreeSpaceCache();
  }
  Serial.printf("SD Card: %s (%s)\n", sdInitialized ? "OK" : "NONE", sdInitialized ? "SD_MMC 1-bit" : "not mounted");

  // 2. PSRAM状態を確認してから録画リングバッファを確保
  Serial.printf("PSRAM: %s | Total: %u | Free before recorder: %u bytes\n",
                psramFound() ? "FOUND" : "NOT FOUND",
                (unsigned)ESP.getPsramSize(), (unsigned)ESP.getFreePsram());
  if (!initRecorderBuffers()) {
    Serial.printf("Recorder Buffer Init Failed! Free PSRAM: %u bytes\n",
                  (unsigned)ESP.getFreePsram());
    while (true) delay(1000);
  }
  Serial.printf("Recorder buffers allocated. Free PSRAM: %u bytes\n",
                (unsigned)ESP.getFreePsram());
  startSdWriterTask();

  // 3. Wi-Fi接続
  initNetwork();

  // 起動時の初期解像度を CAM_FRAME_SIZE の実際の値から設定
  // （#if プリプロセッサでの enum 比較による誤判定を防止）
  if (CAM_FRAME_SIZE == FRAMESIZE_QVGA) {
    setRecordingResolution('Q');
  } else if (CAM_FRAME_SIZE == FRAMESIZE_HVGA) {
    setRecordingResolution('H');
  } else {
    setRecordingResolution('V');
  }

  // 4. カメラ初期化
  if (!initCamera()) {
    Serial.println("Camera Init Failed!");
    while (true) delay(1000);
  }
  Serial.printf("Camera Init OK (%s)\n", psramFound() ? "PSRAM" : "DRAM fallback");

  if (!initLiveFrameCache()) {
    Serial.println("LIVE cache unavailable; recording will continue");
  }

  if (sdInitialized && !recorderFaulted) {
    recSegmentStartMs = millis();
    isRecording = true;
  }

  if (!startCameraCaptureTask()) {
    Serial.println("Camera capture task failed; restarting disabled");
    while (true) delay(1000);
  }
}

void loop() {
  server.handleClient();

  // オンボードLED(GPIO 2)は sdWriterTask のフレーム書き込みと連動。
  // 録画停止時は念のため消灯を維持する。
  if (!isRecording) {
    digitalWrite(SD_LED_PIN, SD_LED_ACTIVE_LOW ? HIGH : LOW);
  }

  if (digitalRead(BUTTON_PIN) == LOW) {
    uint32_t pressStart = millis();
    bool longPressed = false;
    while (digitalRead(BUTTON_PIN) == LOW) {
      if (!longPressed && (millis() - pressStart >= 1500)) {
        longPressed = true;
        if (!isApSetupMode) startSetupApMode();
        else ESP.restart();
      }
      delay(10);
    }
  }

  delay(1);
}
