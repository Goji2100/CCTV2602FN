#pragma once
#include <Arduino.h>

// リングバッファ用コマンド定数
#ifndef CMD_WRITE_FRAME
#define CMD_WRITE_FRAME 1
#endif
#ifndef CMD_ROTATE_FILE
#define CMD_ROTATE_FILE 2
#endif
#ifndef CMD_STOP_REC
#define CMD_STOP_REC    3
#endif

extern bool     sdInitialized;
extern volatile bool isRecording;
extern volatile bool recorderFaulted;
extern volatile uint32_t recSegmentStartMs;
extern uint64_t cachedFreeBytes;
extern uint64_t cachedTotalBytes;
extern uint64_t cachedUsedBytes;

struct RecorderStats {
  uint32_t ringDropCount;
  uint32_t ringUsedBytes;
  uint32_t ringHighWaterBytes;
  uint32_t maxWriterItemUs;
  uint32_t shortWriteCount;
};
void getRecorderStats(RecorderStats &stats);

bool     initSDCard();
uint64_t updateFreeSpaceCache();
bool     initRecorderBuffers();
bool     pushToRing(uint8_t cmd, const uint8_t *data, uint32_t len);
void     startSdWriterTask();
String   getCurrentRecordingName();
uint32_t getCurrentRecordingBytes();

// 動的解像度設定 ('Q'=QVGA, 'H'=HVGA, 'V'=VGA)
extern volatile char     currentResCode;
extern volatile uint16_t currentVideoWidth;
extern volatile uint16_t currentVideoHeight;
void setRecordingResolution(char resCode);
