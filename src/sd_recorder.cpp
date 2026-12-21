#include "config.h"
#include "sd_recorder.h"
#include "sd_access.h"
#include <SD_MMC.h>
#include <time.h>
#include <errno.h>
#include <stdint.h>

#ifndef RING_BUF_SIZE
#define RING_BUF_SIZE (6 * 1024 * 1024)
#endif

bool sdInitialized = false;
volatile bool isRecording = false;
volatile bool recorderFaulted = false;
volatile uint32_t recSegmentStartMs = 0;
uint64_t cachedFreeBytes   = 0;
uint64_t cachedTotalBytes  = 0;
uint64_t cachedUsedBytes   = 0;

// 初期解像度は setup() で CAM_FRAME_SIZE の実行時の値から上書きする
volatile char     currentResCode     = 'V';
volatile uint16_t currentVideoWidth  = 640;
volatile uint16_t currentVideoHeight = 480;

void setRecordingResolution(char resCode) {
  if (resCode == 'Q') {
    currentResCode = 'Q';
    currentVideoWidth = 320;
    currentVideoHeight = 240;
  } else if (resCode == 'H') {
    currentResCode = 'H';
    currentVideoWidth = 480;
    currentVideoHeight = 320;
  } else {
    currentResCode = 'V';
    currentVideoWidth = 640;
    currentVideoHeight = 480;
  }
}

static uint8_t *ringBuf   = nullptr;
static size_t   ringHead  = 0;
static size_t   ringTail  = 0;
static portMUX_TYPE ringMux = portMUX_INITIALIZER_UNLOCKED;

// Non-invasive diagnostics for camera/SD throughput analysis.
static uint32_t ringDropCount = 0;
static uint32_t ringHighWaterBytes = 0;
static uint32_t maxWriterItemUs = 0;
static uint32_t shortWriteCount = 0;

static File aviFile;
static String currentAviPath = "";
static uint32_t frameCount   = 0;
static uint32_t moviDataSize = 0;
static uint32_t aviStartMs   = 0;
static uint32_t unsyncedFileCounter = 0;

struct AviIndexEntry {
  uint32_t offset;
  uint32_t size;
};
static AviIndexEntry *aviIndex = nullptr;
static uint32_t maxIndexEntries = 0;

static size_t writeU32LE(File &f, uint32_t v) {
  uint8_t b[4] = {
    (uint8_t)(v & 0xFF),
    (uint8_t)((v >> 8) & 0xFF),
    (uint8_t)((v >> 16) & 0xFF),
    (uint8_t)((v >> 24) & 0xFF)
  };
  return f.write(b, 4);
}

static void writeU16LE(File &f, uint16_t v) {
  uint8_t b[2] = {
    (uint8_t)(v & 0xFF),
    (uint8_t)((v >> 8) & 0xFF)
  };
  f.write(b, 2);
}

static size_t writeFourCC(File &f, const char *cc) {
  return f.write((const uint8_t *)cc, 4);
}

bool initSDCard() {
  if (!initSdAccessMutex()) {
    Serial.println("SD access mutex creation failed");
    return false;
  }
  SdAccessGuard sdGuard;
  if (!sdGuard.locked()) return false;

  // Freenove ESP32-S3 WROOM: SD_MMC 1-bit mode
  // setPins(CLK, CMD, D0)
  if (!SD_MMC.setPins(SD_MMC_CLK_PIN, SD_MMC_CMD_PIN, SD_MMC_D0_PIN)) {
    Serial.println("SD_MMC.setPins failed");
    return false;
  }

  if (SD_MMC.begin("/sdcard", true, false, SD_MMC_FREQ, 5) &&
      SD_MMC.cardType() != CARD_NONE) {
    Serial.printf("SD Mounted (SD_MMC 1-bit, %u MHz)\n", (unsigned)(SD_MMC_FREQ / 1000));
    if (!SD_MMC.exists("/rec") && !SD_MMC.mkdir("/rec")) {
      Serial.println("Failed to create /rec directory");
      SD_MMC.end();
      return false;
    }
    return true;
  }

  Serial.println("SD Mount Failed! (SD_MMC 1-bit mode)");
  return false;
}

uint64_t updateFreeSpaceCache() {
  SdAccessGuard sdGuard;
  if (!sdGuard.locked()) return cachedFreeBytes;
  if (!sdInitialized) {
    cachedTotalBytes = 0;
    cachedUsedBytes  = 0;
    cachedFreeBytes  = 0;
    return 0;
  }
  uint64_t total = SD_MMC.totalBytes();
  uint64_t used  = SD_MMC.usedBytes();
  cachedTotalBytes = total;
  cachedUsedBytes  = used;
  cachedFreeBytes  = (total > used) ? (total - used) : 0;
  return cachedFreeBytes;
}

static bool storageAtOrAboveLimit() {
  SdAccessGuard sdGuard;
  if (!sdGuard.locked()) return false;
  const uint64_t total = SD_MMC.totalBytes();
  const uint64_t used  = SD_MMC.usedBytes();
  if (total == 0) return false;
  return used * 100ULL >= total * (uint64_t)SD_USAGE_LIMIT_PERCENT;
}

// SD使用率が90%以上なら、日時ファイル名順（古い順）にAVIを削除する。
// この処理はSD Writerタスクから呼び、録画書き込みと同時実行しない。
static void cleanupOldRecordings() {
  SdAccessGuard sdGuard;
  if (!sdGuard.locked()) return;
  if (!sdInitialized) return;
  updateFreeSpaceCache();
  while (storageAtOrAboveLimit()) {
    File root = SD_MMC.open("/rec");
    if (!root) break;

    String oldestName;
    File f = root.openNextFile();
    while (f) {
      if (!f.isDirectory()) {
        String name = String(f.name());
        int pos = name.lastIndexOf('/');
        if (pos >= 0) name = name.substring(pos + 1);
        if (name.endsWith(".avi") && name != currentAviPath.substring(currentAviPath.lastIndexOf('/') + 1)) {
          if (oldestName.length() == 0 || name < oldestName) oldestName = name;
        }
      }
      f.close();
      f = root.openNextFile();
    }
    root.close();
    if (oldestName.length() == 0) break;

    const String path = "/rec/" + oldestName;
    Serial.printf("SD usage >= %u%% -> deleting oldest: %s\n", SD_USAGE_LIMIT_PERCENT, path.c_str());
    if (!SD_MMC.remove(path)) {
      Serial.printf("Failed to delete: %s\n", path.c_str());
      break;
    }
    updateFreeSpaceCache();
    // FATの再走査・削除処理後にIdleタスクへ実行機会を渡す。
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

static String getNextAviFilename() {
  SdAccessGuard sdGuard;
  if (!sdGuard.locked()) return String();
  struct tm timeInfo;
  char buf[48];
  if (getLocalTime(&timeInfo, 20) && timeInfo.tm_year >= (2024 - 1900)) {
    const char r = currentResCode;
    snprintf(buf, sizeof(buf), "/rec/%02d%02d%02d_%02d%02d%02d_%c.avi",
             (timeInfo.tm_year + 1900) % 100, timeInfo.tm_mon + 1, timeInfo.tm_mday,
             timeInfo.tm_hour, timeInfo.tm_min, timeInfo.tm_sec, r);
    String candidate(buf);
    // 同一秒に再起動・再開した場合でも既存ファイルを上書きしない。
    if (!SD_MMC.exists(candidate)) return candidate;
    for (uint8_t suffix = 1; suffix < 100; ++suffix) {
      snprintf(buf, sizeof(buf), "/rec/%02d%02d%02d_%02d%02d%02d_%02u_%c.avi",
               (timeInfo.tm_year + 1900) % 100, timeInfo.tm_mon + 1, timeInfo.tm_mday,
               timeInfo.tm_hour, timeInfo.tm_min, timeInfo.tm_sec, suffix, r);
      candidate = String(buf);
      if (!SD_MMC.exists(candidate)) return candidate;
    }
  }
  // NTP未同期時は誤った日時を付けず、未同期であることを名前に明示する。
  do {
    snprintf(buf, sizeof(buf), "/rec/unsynced_%lu_%c.avi", (unsigned long)++unsyncedFileCounter, (char)currentResCode);
  } while (SD_MMC.exists(buf));
  Serial.println("WARNING: NTP time unavailable; using unsynced filename");
  return String(buf);
}

static void writeAviHeaderPlaceholder(File &f, uint16_t width, uint16_t height, uint32_t fps) {
  uint32_t usPerFrame = (fps > 0) ? (1000000UL / fps) : 66666UL;

  writeFourCC(f, "RIFF");
  writeU32LE(f, 0); // [4] 後で更新
  writeFourCC(f, "AVI ");

  writeFourCC(f, "LIST");
  writeU32LE(f, 192);
  writeFourCC(f, "hdrl");

  writeFourCC(f, "avih");
  writeU32LE(f, 56);
  writeU32LE(f, usPerFrame);
  writeU32LE(f, 1000000);
  writeU32LE(f, 0);
  writeU32LE(f, 0x10); // AVIF_HASINDEX
  writeU32LE(f, 0);    // [48] totalFrames 後で更新
  writeU32LE(f, 0);
  writeU32LE(f, 1);
  writeU32LE(f, 100000);
  writeU32LE(f, width);
  writeU32LE(f, height);
  writeU32LE(f, 0); writeU32LE(f, 0); writeU32LE(f, 0); writeU32LE(f, 0);

  writeFourCC(f, "LIST");
  writeU32LE(f, 116);
  writeFourCC(f, "strl");

  writeFourCC(f, "strh");
  writeU32LE(f, 56);
  writeFourCC(f, "vids");
  writeFourCC(f, "MJPG");
  writeU32LE(f, 0);
  writeU16LE(f, 0);
  writeU16LE(f, 0);
  writeU32LE(f, 0);
  writeU32LE(f, 1);
  writeU32LE(f, fps);
  writeU32LE(f, 0);
  writeU32LE(f, 0);    // [140] streamLength 後で更新
  writeU32LE(f, 100000);
  writeU32LE(f, 0xFFFFFFFF);
  writeU32LE(f, 0);
  writeU16LE(f, 0); writeU16LE(f, 0);
  writeU16LE(f, width); writeU16LE(f, height);

  writeFourCC(f, "strf");
  writeU32LE(f, 40);
  writeU32LE(f, 40);
  writeU32LE(f, width);
  writeU32LE(f, height);
  writeU16LE(f, 1);
  writeU16LE(f, 24);
  writeFourCC(f, "MJPG");
  writeU32LE(f, width * height * 3);
  writeU32LE(f, 0); writeU32LE(f, 0); writeU32LE(f, 0); writeU32LE(f, 0);

  writeFourCC(f, "LIST");
  writeU32LE(f, 0);    // [216] moviSize 後で更新
  writeFourCC(f, "movi");
}

static void startNewAviFile() {
  if (!sdInitialized || recorderFaulted) return;
  cleanupOldRecordings();

  currentAviPath = getNextAviFilename();
  aviFile = SD_MMC.open(currentAviPath, FILE_WRITE);
  if (!aviFile) {
    Serial.printf("Failed to open AVI for write: %s\n", currentAviPath.c_str());
    currentAviPath = "";
    return;
  }

  frameCount   = 0;
  moviDataSize = 4; // "movi" 4 bytes
  aviStartMs   = millis();
  // 開始時は仮の25fpsでヘッダーを書き込み、終了時(finishCurrentAviFile)に実測fpsで更新する。
  writeAviHeaderPlaceholder(aviFile, currentVideoWidth, currentVideoHeight, 25);
  Serial.printf("REC START: %s\n", currentAviPath.c_str());
}

// 定期flushは診断試験のため無効化。
// 録画停止時のfinishCurrentAviFile()、異常停止時のflush/closeは維持する。
#if AVI_PERIODIC_FLUSH_ENABLED
static void checkpointCurrentAviFile() {
  if (!aviFile) return;
  aviFile.flush();
}
#endif

static void finishCurrentAviFile() {
  if (!aviFile) return;

  uint32_t idx1Size = frameCount * 16;
  writeFourCC(aviFile, "idx1");
  writeU32LE(aviFile, idx1Size);
  for (uint32_t i = 0; i < frameCount; i++) {
    writeFourCC(aviFile, "00dc");
    writeU32LE(aviFile, 0x10); // AVIIF_KEYFRAME
    writeU32LE(aviFile, aviIndex[i].offset);
    writeU32LE(aviFile, aviIndex[i].size);
  }

  uint32_t fileSize = (uint32_t)aviFile.position();
  uint32_t riffSize = (fileSize > 8) ? (fileSize - 8) : 0;

  // 実測録画時間とフレーム数から実際のfpsを算出（1〜60fpsにクランプ）
  const uint32_t elapsedMs = (aviStartMs > 0) ? (uint32_t)(millis() - aviStartMs) : 0;
  uint32_t actualFps = 25;
  uint32_t actualUsPerFrame = 40000;
  if (frameCount >= 2 && elapsedMs >= 200) {
    actualUsPerFrame = (uint32_t)(((uint64_t)elapsedMs * 1000ULL) / frameCount);
    if (actualUsPerFrame < 16666UL) actualUsPerFrame = 16666UL;   // max 60fps
    if (actualUsPerFrame > 1000000UL) actualUsPerFrame = 1000000UL; // min 1fps
    actualFps = (uint32_t)((1000000ULL + (actualUsPerFrame / 2)) / actualUsPerFrame);
    if (actualFps < 1) actualFps = 1;
    if (actualFps > 60) actualFps = 60;
  }

  aviFile.seek(4);
  writeU32LE(aviFile, riffSize);

  aviFile.seek(32);  // avih.dwMicroSecPerFrame
  writeU32LE(aviFile, actualUsPerFrame);

  aviFile.seek(48);
  writeU32LE(aviFile, frameCount);

  aviFile.seek(132); // strh.dwRate (dwScale=1)
  writeU32LE(aviFile, actualFps);

  aviFile.seek(140);
  writeU32LE(aviFile, frameCount);

  aviFile.seek(216);
  writeU32LE(aviFile, moviDataSize);

  aviFile.flush();
  aviFile.close();
  Serial.printf("REC SAVED: %s (%lu frames, %lu ms, ~%lu fps, %lu bytes)\n",
                currentAviPath.c_str(), (unsigned long)frameCount,
                (unsigned long)elapsedMs, (unsigned long)actualFps, (unsigned long)fileSize);
  currentAviPath = "";
  frameCount   = 0;
  moviDataSize = 0;
  aviStartMs   = 0;
  updateFreeSpaceCache();
}

bool initRecorderBuffers() {
  ringBuf = (uint8_t *)ps_malloc(RING_BUF_SIZE);
  if (!ringBuf) return false;

  maxIndexEntries = MAX_INDEX_FRAMES;
  aviIndex = (AviIndexEntry *)ps_malloc(sizeof(AviIndexEntry) * maxIndexEntries);
  if (!aviIndex) return false;

  ringHead = 0;
  ringTail = 0;
  return true;
}

static size_t ringFreeSpace() {
  if (ringHead >= ringTail) {
    return RING_BUF_SIZE - (ringHead - ringTail) - 1;
  }
  return (ringTail - ringHead) - 1;
}

static void ringWriteBytes(const uint8_t *src, size_t len) {
  size_t first = RING_BUF_SIZE - ringHead;
  if (first >= len) {
    memcpy(ringBuf + ringHead, src, len);
    ringHead = (ringHead + len) % RING_BUF_SIZE;
  } else {
    memcpy(ringBuf + ringHead, src, first);
    memcpy(ringBuf, src + first, len - first);
    ringHead = len - first;
  }
}

static void ringReadBytes(uint8_t *dst, size_t len) {
  size_t first = RING_BUF_SIZE - ringTail;
  if (first >= len) {
    memcpy(dst, ringBuf + ringTail, len);
    ringTail = (ringTail + len) % RING_BUF_SIZE;
  } else {
    memcpy(dst, ringBuf + ringTail, first);
    memcpy(dst + first, ringBuf, len - first);
    ringTail = len - first;
  }
}

bool pushToRing(uint8_t cmd, const uint8_t *data, uint32_t len) {
  if (!ringBuf) return false;
  size_t needed = 5 + len;

  portENTER_CRITICAL(&ringMux);
  if (ringFreeSpace() < needed) {
    if (cmd == CMD_WRITE_FRAME) ringDropCount++;
    portEXIT_CRITICAL(&ringMux);
    return false;
  }
  uint8_t hdr[5];
  hdr[0] = cmd;
  memcpy(hdr + 1, &len, 4);
  ringWriteBytes(hdr, 5);
  if (len > 0 && data != nullptr) {
    ringWriteBytes(data, len);
  }
  const uint32_t usedBytes = (uint32_t)(RING_BUF_SIZE - 1 - ringFreeSpace());
  if (usedBytes > ringHighWaterBytes) ringHighWaterBytes = usedBytes;
  portEXIT_CRITICAL(&ringMux);
  return true;
}

// SD書き込み異常時は録画をラッチ停止する。破損したAVIを正常終了扱いで
// idx1/ヘッダー更新しない。File.close() が内部の fclose() を実行する。
static void abortRecordingOnStorageError(const char *reason, int writeErrno,
                                          int positionErrno, int sizeErrno) {
  if (recorderFaulted) return;

  recorderFaulted = true;
  isRecording = false;

  Serial.println("=== RECORDER STORAGE ERROR: RECORDING ABORTED ===");
  Serial.printf("reason=%s errno(write/position/size)=%d/%d/%d\n",
                reason, writeErrno, positionErrno, sizeErrno);
  Serial.printf("file=%s frames_written=%lu\n", currentAviPath.c_str(),
                (unsigned long)frameCount);

  // カメラ側から新しいフレームが投入されないようにし、
  // すでにキューに残っている未書き込みフレームも破棄する。
  portENTER_CRITICAL(&ringMux);
  ringTail = ringHead;
  portEXIT_CRITICAL(&ringMux);

  if (aviFile) {
    // flushの戻り値はFile APIから取得できない。close()内のfcloseも実行する。
    aviFile.flush();
    aviFile.close();
  }

  Serial.println("RECORDER FAULT LATCHED. Reboot required to retry recording.");
  Serial.println("=== END RECORDER STORAGE ERROR ===");
}

static void sdWriterTask(void *param) {
  uint8_t *frameCopy = (uint8_t *)ps_malloc(120 * 1024);
  while (true) {
    portENTER_CRITICAL(&ringMux);
    bool hasData = (ringHead != ringTail);
    uint8_t cmd = 0;
    uint32_t len = 0;
    if (hasData) {
      uint8_t hdr[5];
      ringReadBytes(hdr, 5);
      cmd = hdr[0];
      memcpy(&len, hdr + 1, 4);
      if (len > 0 && len <= 120 * 1024 && frameCopy) {
        ringReadBytes(frameCopy, len);
      } else if (len > 0) {
        ringTail = (ringTail + len) % RING_BUF_SIZE;
        len = 0;
      }
    }
    portEXIT_CRITICAL(&ringMux);

    if (!hasData) {
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }

    if (recorderFaulted) {
      // 異常停止後に残ったコマンドは処理しない。
    } else if (cmd == CMD_WRITE_FRAME && len > 0 && frameCopy) {
      SdAccessGuard sdGuard;
      if (!sdGuard.locked()) { vTaskDelay(pdMS_TO_TICKS(1)); continue; }
      const uint32_t writerItemStartUs = micros();
      bool shortWrite = false;
      if (!aviFile && sdInitialized) {
        startNewAviFile();
      }
      if (aviFile && frameCount < maxIndexEntries) {
        // オンボードLED(GPIO 2, アクティブHIGH): 書き込み開始で点灯
        digitalWrite(SD_LED_PIN, SD_LED_ACTIVE_LOW ? LOW : HIGH);

        uint32_t chunkOffset = moviDataSize;
        const bool fileValidBefore = (bool)aviFile;

        errno = 0;
        const size_t fourccWritten = writeFourCC(aviFile, "00dc");
        const int fourccErrno = errno;
        errno = 0;
        const size_t lengthWritten = writeU32LE(aviFile, len);
        const int lengthErrno = errno;
        errno = 0;
        const size_t jpegWritten = aviFile.write(frameCopy, len);
        const int jpegErrno = errno;

        const bool writeFailed = (fourccWritten != 4 || lengthWritten != 4 ||
                                  jpegWritten != len || fourccErrno != 0 ||
                                  lengthErrno != 0 || jpegErrno != 0);
        if (writeFailed) {
          shortWrite = true;
          Serial.printf("ERROR: SD frame write failure: header=%u/4,%u/4 JPEG=%u/%u\n",
                        (unsigned)fourccWritten, (unsigned)lengthWritten,
                        (unsigned)jpegWritten, (unsigned)len);
          Serial.printf("path=%s frame=%lu fileValid=%u\n", currentAviPath.c_str(),
                        (unsigned long)frameCount, fileValidBefore ? 1U : 0U);
          Serial.printf("fourccErrno=%d lengthErrno=%d JPEGerrno=%d\n",
                        fourccErrno, lengthErrno, jpegErrno);
          RecorderStats errorStats;
          getRecorderStats(errorStats);
          const uint32_t failedItemUs = (uint32_t)(micros() - writerItemStartUs);
          Serial.printf("frameBytes=%u writerItemMs=%.2f freePSRAM=%uKB\n",
                        (unsigned)len, failedItemUs / 1000.0f,
                        (unsigned)(ESP.getFreePsram() / 1024));
          Serial.printf("ringUsed=%luKB ringPeak=%luKB ringDrops=%lu shortWrites=%lu maxWriterMs=%.2f\n",
                        (unsigned long)(errorStats.ringUsedBytes / 1024),
                        (unsigned long)(errorStats.ringHighWaterBytes / 1024),
                        (unsigned long)errorStats.ringDropCount,
                        (unsigned long)errorStats.shortWriteCount,
                        errorStats.maxWriterItemUs / 1000.0f);
          Serial.printf("cardType=%u totalBytes=%llu usedBytes=%llu\n",
                        (unsigned)SD_MMC.cardType(), (unsigned long long)SD_MMC.totalBytes(),
                        (unsigned long long)SD_MMC.usedBytes());
          abortRecordingOnStorageError("frame write", jpegErrno ? jpegErrno :
                                        (fourccErrno ? fourccErrno : lengthErrno), 0, 0);
        } else {
          const uint32_t pad = (len & 1) ? 1 : 0;
          if (pad) {
            uint8_t z = 0;
            errno = 0;
            const size_t padWritten = aviFile.write(&z, 1);
            const int padErrno = errno;
            if (padWritten != 1 || padErrno != 0) {
              shortWrite = true;
              Serial.printf("ERROR: SD AVI pad write failed: %u/1 errno=%d\n",
                            (unsigned)padWritten, padErrno);
              abortRecordingOnStorageError("AVI pad write", padErrno, 0, 0);
            }
          }
          if (!recorderFaulted) {
            aviIndex[frameCount].offset = chunkOffset;
            aviIndex[frameCount].size   = len;
            frameCount++;
            moviDataSize += 8 + len + pad;
          }
        }
        // オンボードLED: 書き込み終了で消灯
        digitalWrite(SD_LED_PIN, SD_LED_ACTIVE_LOW ? HIGH : LOW);
      }
      const uint32_t writerItemElapsedUs = (uint32_t)(micros() - writerItemStartUs);
      portENTER_CRITICAL(&ringMux);
      if (writerItemElapsedUs > maxWriterItemUs) maxWriterItemUs = writerItemElapsedUs;
      if (shortWrite) shortWriteCount++;
      portEXIT_CRITICAL(&ringMux);
    } else if (cmd == CMD_ROTATE_FILE || cmd == CMD_STOP_REC) {
      SdAccessGuard sdGuard;
      if (sdGuard.locked()) finishCurrentAviFile();
    }

    // 録画データが連続していてもCPU 0のIdleタスクを飢餓状態にしない。
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

void startSdWriterTask() {
  xTaskCreatePinnedToCore(sdWriterTask, "sdWriter", 8192, nullptr, 1, nullptr, 0);
}

void getRecorderStats(RecorderStats &stats) {
  portENTER_CRITICAL(&ringMux);
  stats.ringDropCount = ringDropCount;
  stats.ringUsedBytes = (uint32_t)(RING_BUF_SIZE - 1 - ringFreeSpace());
  stats.ringHighWaterBytes = ringHighWaterBytes;
  stats.maxWriterItemUs = maxWriterItemUs;
  stats.shortWriteCount = shortWriteCount;
  portEXIT_CRITICAL(&ringMux);
}

String getCurrentRecordingName() {
  if (currentAviPath == "") return "---";
  int pos = currentAviPath.lastIndexOf('/');
  return (pos >= 0) ? currentAviPath.substring(pos + 1) : currentAviPath;
}

uint32_t getCurrentRecordingBytes() {
  if (!isRecording || currentAviPath == "") return 0;
  // RIFF/hdrl/moviヘッダ先頭 216バイト + moviDataSize（"movi" 4バイト込み）
  return 216 + moviDataSize;
}
