#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include "config.h"

extern WebServer server;
extern String savedSsid;
extern String savedPass;
extern bool isApSetupMode;

void setupWebRoutes();
void startMjpegStreamServer();
// カメラタスクから最新JPEGをキャッシュし、Web側はキャッシュを配信する
bool initLiveFrameCache();
void updateLiveFrameCache(const uint8_t *data, size_t len);
