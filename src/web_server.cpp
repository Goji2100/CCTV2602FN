#include "web_server.h"
#include "config.h"
#include "sd_recorder.h"
#include "sd_access.h"
#include "esp_camera.h"
#include <WiFi.h>
#include <Preferences.h>
#include <SD_MMC.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <vector>
#include <algorithm>

WebServer server(80);
bool   isApSetupMode = false;
String savedSsid     = "";
String savedPass     = "";

// main.cpp のカメラ取得タスクと共有する診断用フラグ。
extern volatile bool cameraPauseRequested;
extern volatile bool cameraIsPaused;
extern bool applyCameraResolution(char resCode);

// LIVE配信用の最新JPEGキャッシュ。
static constexpr size_t LIVE_FRAME_MAX = 120 * 1024;
static uint8_t *liveLatestBuf = nullptr;
static uint8_t *liveSendBuf = nullptr;
static size_t liveLatestLen = 0;
static SemaphoreHandle_t liveCacheMutex = nullptr;

// Every web-side filesystem operation takes the same application SD mutex as the recorder.
static File sdOpen(const String &path, const char *mode = FILE_READ) { SdAccessGuard g; return g.locked() ? SD_MMC.open(path, mode) : File(); }
static bool sdExists(const String &path) { SdAccessGuard g; return g.locked() && SD_MMC.exists(path); }
static bool sdRemove(const String &path) { SdAccessGuard g; return g.locked() && SD_MMC.remove(path); }
static size_t sdFileRead(File &f, uint8_t *b, size_t n) { SdAccessGuard g; return g.locked() ? f.read(b, n) : 0; }
static bool sdFileSeek(File &f, uint32_t p) { SdAccessGuard g; return g.locked() && f.seek(p); }
static size_t sdFileSize(File &f) { SdAccessGuard g; return g.locked() ? f.size() : 0; }
static void sdFileClose(File &f) { SdAccessGuard g; if (g.locked()) f.close(); }
static File sdOpenNextFile(File &f) { SdAccessGuard g; return g.locked() ? f.openNextFile() : File(); }
static bool sdFileIsDirectory(File &f) { SdAccessGuard g; return g.locked() && f.isDirectory(); }
static String sdFileName(File &f) { SdAccessGuard g; return g.locked() ? String(f.name()) : String(); }

bool initLiveFrameCache() {
  liveLatestBuf = (uint8_t *)ps_malloc(LIVE_FRAME_MAX);
  liveSendBuf   = (uint8_t *)ps_malloc(LIVE_FRAME_MAX);
  liveCacheMutex = xSemaphoreCreateMutex();
  if (!liveLatestBuf || !liveSendBuf || !liveCacheMutex) {
    Serial.println("LIVE cache allocation failed");
    return false;
  }
  liveLatestLen = 0;
  Serial.println("LIVE cache allocated in PSRAM");
  return true;
}

void updateLiveFrameCache(const uint8_t *data, size_t len) {
  if (!liveLatestBuf || !liveCacheMutex || !data || len == 0 || len > LIVE_FRAME_MAX) return;
  if (xSemaphoreTake(liveCacheMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
    memcpy(liveLatestBuf, data, len);
    liveLatestLen = len;
    xSemaphoreGive(liveCacheMutex);
  }
}

static bool checkAuth() {
  if (isApSetupMode) return true;
  if (!server.authenticate(WEB_AUTH_USER, WEB_AUTH_PASS)) {
    server.requestAuthentication();
    return false;
  }
  return true;
}

static String formatDisplayName(String name) {
  int pos = name.lastIndexOf('/');
  if (pos >= 0) name = name.substring(pos + 1);
  // if (name.endsWith(".avi")) name = name.substring(0, name.length() - 4);
  return name;
}

static bool isSafeAviFilename(const String &name) {
  if (name.length() == 0 || !name.endsWith(".avi")) return false;
  for (size_t i = 0; i < name.length(); ++i) {
    const char c = name[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return false;
  }
  return name.indexOf("..") < 0;
}

static void handleRoot() {
  if (!checkAuth()) return;

  String html = R"rawliteral(
<!DOCTYPE html>
<html lang="ja">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32-S3 監視カメラ</title>
<style>
  body{font-family:sans-serif;background:#111;color:#eee;margin:0;padding:16px}
  h1{font-size:1.2rem;margin:0 0 12px}
  .card{background:#1e1e1e;border-radius:8px;padding:14px;margin-bottom:14px}
  .btn{display:inline-flex;align-items:center;justify-content:center;height:34px;padding:0 12px;border-radius:6px;text-decoration:none;color:#fff;background:#0a84ff;border:none;cursor:pointer;font-size:.88rem;font-family:inherit;line-height:1;box-sizing:border-box;vertical-align:middle;-webkit-appearance:none;margin:2px 4px 2px 0;white-space:nowrap}
  .btn-red{background:#d93025}
  .btn-gray{background:#444}
  table{width:100%;border-collapse:collapse;font-size:.9rem}
  th,td{padding:8px 6px;border-bottom:1px solid #333;text-align:left;vertical-align:middle}
  .ops{white-space:nowrap}
  @media(max-width:600px){
    thead,tr.hdr{display:none}
    tr.file-row{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;padding:8px 0;border-bottom:1px solid #333}
    tr.file-row td{border:none;padding:2px 4px}
    tr.file-row td.ops{width:100%;margin-top:4px}
  }
  input{width:100%;box-sizing:border-box;padding:8px;margin:6px 0 12px;border-radius:4px;border:1px solid #444;background:#222;color:#fff}
  input[type=checkbox]{width:auto;padding:0;margin:0;vertical-align:middle}
  .top-row{display:flex;align-items:center;justify-content:space-between;flex-wrap:wrap;gap:8px;color:#aaa;font-size:.82rem;margin:-4px 0 12px}
  .auto-chk{display:inline-flex;align-items:center;gap:6px;color:#eee;cursor:pointer;user-select:none}
  #liveBox{display:none;margin-top:10px;text-align:center}
  #liveImg{max-width:100%;border-radius:6px;border:1px solid #444}
</style>
</head>
<body>
<h1>ESP32-S3 監視カメラ</h1>
)rawliteral";

  html += "<div class='top-row'><span>Firmware: " + String(CCTV_PROJECT_NAME) + " v" + String(CCTV_FIRMWARE_VERSION) + "</span>"
          "<label class='auto-chk'><input type='checkbox' id='autoReload' checked>自動更新 (10秒)</label></div>";
  html += "<div class='card'>";

  // SD容量・使用率はキャッシュを参照し、管理画面アクセス時のSDアクセスを削減
  const uint32_t sdUsagePercent = (cachedTotalBytes > 0)
      ? (uint32_t)((cachedUsedBytes * 100ULL) / cachedTotalBytes) : 0;
  html += "<div>SD: <b>" + String((unsigned long)(cachedUsedBytes / (1024 * 1024))) +
          " / " + String((unsigned long)(cachedTotalBytes / (1024 * 1024))) + " MB</b>";
  html += " (" + String(sdUsagePercent) + "%使用)</div>";

  String curName = getCurrentRecordingName();
  uint32_t curBytes = getCurrentRecordingBytes();

#if (0)
  html += "<div>録画中: <b>" + (curName == "---" ? curName : formatDisplayName(curName)) + "</b>";
  if (curName != "---" && curBytes > 0) {
    html += " (" + String(curBytes / 1024) + " KB)";
  }
  html += "</div>";
#endif

  if (isApSetupMode) {
    html += "<div>Wi-Fi: <b>APモード</b> / チップ温度: <b>" +
            String(temperatureRead(), 1) + " ℃</b></div>";
  } else {
    html += "<div>Wi-Fi: <b>" + String(WiFi.RSSI()) +
            " dBm</b> / Temp: <b>" +
            String(temperatureRead(), 1) + " ℃</b></div>";
  }

  html += "<div style='margin-top:10px'>";
  html += "<button class='btn' onclick='toggleLive()'>▶ LIVE視聴</button>";
  const String selQ = (currentResCode == 'Q') ? " selected" : "";
  const String selH = (currentResCode == 'H') ? " selected" : "";
  const String selV = (currentResCode == 'V') ? " selected" : "";
  if (isRecording) {
    html += R"rawliteral(<select name='res' disabled style='height:34px;border-radius:6px;background:#1a1a1a;color:#bbb;border:1px solid #333;padding:0 8px;vertical-align:middle;margin:2px 4px 2px 0;font-size:.88rem;opacity:0.85'>
)rawliteral";
    html += "<option value='Q'" + selQ + ">QVGA (320x240)</option>";
    html += "<option value='H'" + selH + ">HVGA (480x320)</option>";
    html += "<option value='V'" + selV + ">VGA (640x480)</option>";
    html += R"rawliteral(</select>
<a class='btn btn-red' href='/rec?cmd=stop'>■ 録画停止</a>)rawliteral";
  } else {
    html += R"rawliteral(<form method='GET' action='/rec' style='display:inline;margin:0'>
<input type='hidden' name='cmd' value='start'>
<select name='res' onchange='changeRes(this.value)' style='height:34px;border-radius:6px;background:#222;color:#fff;border:1px solid #444;padding:0 8px;vertical-align:middle;margin:2px 4px 2px 0;font-size:.88rem'>
)rawliteral";
    html += "<option value='Q'" + selQ + ">QVGA (320x240)</option>";
    html += "<option value='H'" + selH + ">HVGA (480x320)</option>";
    html += "<option value='V'" + selV + ">VGA (640x480)</option>";
    html += R"rawliteral(</select>
<button class='btn' type='submit'>● 録画開始</button></form>)rawliteral";
  }
  html += "</div>";
  html += "<div id='liveBox'><img id='liveImg' src=''></div>";
  html += "</div>";

  html += "<div class='card'><b>録画ファイル一覧</b><table><tr class='hdr'><th>ファイル名</th><th>サイズ</th><th>操作</th></tr>";
  if (sdInitialized) {
    struct FileItem {
      String name;
      String disp;
      size_t size;
      bool active;
    };
    std::vector<FileItem> items;
    SdAccessGuard listingGuard;
    if (listingGuard.locked()) {
      File root = sdOpen("/rec");
      if (root) {
        File f = sdOpenNextFile(root);
        while (f) {
          if (!sdFileIsDirectory(f)) {
            String name = String(sdFileName(f));
            int pos = name.lastIndexOf('/');
            if (pos >= 0) name = name.substring(pos + 1);
            if (name.endsWith(".avi")) {
              const bool active = (name == curName);
              size_t sz = active ? (size_t)curBytes : sdFileSize(f);
              items.push_back({name, formatDisplayName(name), sz, active});
            }
          }
          sdFileClose(f);
          f = sdOpenNextFile(root);
        }
        sdFileClose(root);
      }
    }
    // 新しい順（降順）にソート
    std::sort(items.begin(), items.end(), [](const FileItem &a, const FileItem &b) {
      return a.disp > b.disp;
    });
    for (const auto &it : items) {
      const String nameStyle = it.active ? " style='color:#ffd60a'" : "";
      html += "<tr class='file-row'><td" + nameStyle + ">" + it.disp + "</td><td>" + String(it.size / 1024) + " KB</td><td class='ops'>";
      if (it.active) {
        html += "<span style='color:#ff453a;font-weight:bold'>録画中</span>";
      } else {
        html += "<a class='btn' href='/play?file=" + it.name + "'>▶ 再生</a>";
        html += "<a class='btn btn-gray' href='/download?file=" + it.name + "'>DL</a>";
        html += "<form method='POST' action='/delete' style='display:inline;margin:0' onsubmit='return confirm(\"削除しますか？\")'>";
        html += "<input type='hidden' name='file' value='" + it.name + "'>";
        html += "<button class='btn btn-red' type='submit'>削除</button></form>";
      }
      html += "</td></tr>";
    }
  }
  html += "</table></div>";

  html += R"rawliteral(
<div class='card'>
  <b>Wi-Fi 設定</b>
  <form method='POST' action='/wifi'>
    <label>SSID</label><input type='text' name='ssid' value=')rawliteral" + savedSsid + R"rawliteral(' required>
    <label>パスワード</label><input type='password' name='pass' placeholder='変更する場合のみ入力'>
    <button class='btn' type='submit'>保存して再起動</button>
  </form>
</div>
<script>
let liveTimer = null;
let liveActive = false;
function toggleLive(){
  const box = document.getElementById('liveBox');
  const img = document.getElementById('liveImg');
  if(liveActive){
    liveActive = false;
    box.style.display = 'none';
    if(liveTimer) clearTimeout(liveTimer);
    liveTimer = null;
    img.removeAttribute('src');
  } else {
    liveActive = true;
    box.style.display = 'block';
    const refresh = () => {
      if(!liveActive) return;
      img.onload = () => { if(liveActive) liveTimer = setTimeout(refresh, 50); };
      img.onerror = () => { if(liveActive) liveTimer = setTimeout(refresh, 500); };
      img.src = '/snap?t=' + Date.now();
    };
    refresh();
  }
}
async function changeRes(res) {
  try {
    const r = await fetch('/res?res=' + encodeURIComponent(res), { cache: 'no-store' });
    if (!r.ok) {
      alert('解像度の変更に失敗しました: ' + await r.text());
      return;
    }
    if (liveActive) {
      const img = document.getElementById('liveImg');
      img.src = '/snap?t=' + Date.now();
    }
  } catch (e) {
    alert('通信エラー: ' + e.message);
  }
}
const autoReloadEl = document.getElementById('autoReload');
if (autoReloadEl) {
  const savedAuto = localStorage.getItem('cctv_auto_reload');
  if (savedAuto === '0') autoReloadEl.checked = false;
  autoReloadEl.addEventListener('change', () => {
    localStorage.setItem('cctv_auto_reload', autoReloadEl.checked ? '1' : '0');
  });
  setInterval(() => {
    const tag = document.activeElement ? document.activeElement.tagName : '';
    const isTextInput = (tag === 'INPUT' && document.activeElement.type !== 'checkbox');
    if (autoReloadEl.checked && !liveActive && !document.hidden && !isTextInput) {
      location.reload();
    }
  }, 10000);
}
</script>
</body></html>
)rawliteral";

  server.send(200, "text/html", html);
}

static void handleSnap() {
  if (!checkAuth()) return;
  if (!liveLatestBuf || !liveSendBuf || !liveCacheMutex) {
    server.send(503, "text/plain", "LIVE cache unavailable");
    return;
  }

  size_t len = 0;
  if (xSemaphoreTake(liveCacheMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    len = liveLatestLen;
    if (len > 0 && len <= LIVE_FRAME_MAX) {
      memcpy(liveSendBuf, liveLatestBuf, len);
    }
    xSemaphoreGive(liveCacheMutex);
  }
  if (len == 0 || len > LIVE_FRAME_MAX) {
    server.send(503, "text/plain", "Waiting for camera frame");
    return;
  }

  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  server.sendHeader("Pragma", "no-cache");
  server.setContentLength(len);
  server.send(200, "image/jpeg", "");
  WiFiClient client = server.client();
  client.setNoDelay(true);  // 遅延ACK待ちを回避
  size_t sent = 0;
  while (sent < len && client.connected()) {
    const size_t left = len - sent;
    const size_t chunk = left > 4096 ? 4096 : left;
    size_t n = client.write(liveSendBuf + sent, chunk);
    if (n == 0) break;
    sent += n;
    delay(0);
  }
}

static void handleRecControl() {
  if (!checkAuth()) return;
  String cmd = server.arg("cmd");
  if (cmd == "stop") {
    isRecording = false;
    pushToRing(CMD_STOP_REC, nullptr, 0);
    // AVIファイルのクローズ完了(currentAviPath="")を最大2秒待つ
    const uint32_t waitStart = millis();
    while (getCurrentRecordingName() != "---" && (millis() - waitStart < 2000)) {
      delay(10);
    }
  } else if (cmd == "start") {
    if (sdInitialized && !recorderFaulted) {
      String resArg = server.arg("res");
      if (resArg.length() > 0) {
        char rc = (char)toupper(resArg[0]);
        if (rc == 'Q' || rc == 'H' || rc == 'V') {
          applyCameraResolution(rc);
        }
      }
      recSegmentStartMs = millis();
      isRecording = true;
      // 新しいAVIファイルが開かれるのを最大500ms待つ（画面更新直後の「録画中: ---」防止）
      const uint32_t waitStart = millis();
      while (getCurrentRecordingName() == "---" && (millis() - waitStart < 500)) {
        delay(10);
      }
    } else if (recorderFaulted) {
      server.send(409, "text/plain; charset=utf-8",
                  "録画ストレージ異常で停止しました。再起動するまで録画を再開できません。");
      return;
    }
  }
  server.sendHeader("Location", "/");
  server.send(302, "text/plain", "");
}

static void handleSetResolution() {
  if (!checkAuth()) return;
  if (isRecording) {
    server.send(409, "text/plain; charset=utf-8", "録画中は解像度を変更できません");
    return;
  }
  String resArg = server.arg("res");
  if (resArg.length() == 0) {
    server.send(400, "text/plain; charset=utf-8", "Missing res");
    return;
  }
  char rc = (char)toupper(resArg[0]);
  if (applyCameraResolution(rc)) {
    server.send(200, "text/plain; charset=utf-8", String("OK:") + rc);
  } else {
    server.send(500, "text/plain; charset=utf-8", "Resolution change failed");
  }
}

static void handlePlay() {
  if (!checkAuth()) return;
  String file = server.arg("file");
  if (!isSafeAviFilename(file)) {
    server.send(400, "text/plain; charset=utf-8", "Invalid filename");
    return;
  }

  String html = R"rawliteral(<!DOCTYPE html>
<html lang="ja">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>録画再生</title>
<style>
  body{background:#111;color:#eee;font-family:sans-serif;text-align:center;padding:14px}
  .player-wrap{display:inline-block;max-width:100%}
  .player-wrap img{display:block;max-width:100%;border:1px solid #444;border-radius:6px;margin:0 auto}
  .player-wrap input[type=range]{display:block;width:100%;box-sizing:border-box;margin:14px 0 8px}
  .bar{display:flex;gap:10px;justify-content:center;align-items:center;flex-wrap:wrap}
  button{display:inline-flex;align-items:center;justify-content:center;height:40px;min-width:44px;padding:0 12px;background:#087df0;color:white;border:0;border-radius:6px;cursor:pointer}
  button svg{width:20px;height:20px;fill:currentColor;display:block}
  #speed{font-size:.9rem}
  #stamp{font-size:1.05rem;margin:10px 0 6px}
  #status{color:#ff6b6b;font-size:.9rem;margin-top:6px;min-height:1.2em}
</style>
</head>
<body>
<h3>)rawliteral" + formatDisplayName(file) + R"rawliteral(</h3>
<div style='color:#aaa;font-size:.8rem;margin-bottom:8px'>)rawliteral" + String(CCTV_PROJECT_NAME) + " v" + String(CCTV_FIRMWARE_VERSION) + R"rawliteral(</div>
<div class='player-wrap'>
  <img id='frame' alt='録画フレーム'>
  <div id='stamp'>読み込み中...</div>
  <input id='seek' type='range' min='0' max='0' value='0' disabled>
</div>
<div class='bar'>
  <button id='back10' title='10秒戻る'><svg viewBox='0 0 22 24'><path d='M4 6h2v12H4zm2.5 6l7-6v12zm7 0l7-6v12z'/></svg></button>
  <button id='prev' title='1フレーム戻る'><svg viewBox='0 0 22 24'><path d='M6 6h2v12H6zm3.5 6l8.5 6V6z'/></svg></button>
  <button id='play' title='再生/一時停止'></button>
  <button id='next' title='1フレーム進む'><svg viewBox='0 0 22 24'><path d='M6 18l8.5-6L6 6v12zM16 6v12h2V6h-2z'/></svg></button>
  <button id='fwd10' title='10秒進む'><svg viewBox='0 0 22 24'><path d='M3.5 6l7 6-7 6zm7 0l7 6-7 6zM18 6h2v12h-2z'/></svg></button>
  <button id='speed' style='background:#444'>1x</button>
</div>
<div id='status'></div>
<p><a id='back' href='/' style='color:#0a84ff'>← 一覧へ戻る</a></p>
<script>
const file = ')rawliteral" + file + R"rawliteral(';
const seek = document.getElementById('seek');
const img = document.getElementById('frame');
const stamp = document.getElementById('stamp');
const statusEl = document.getElementById('status');
const playBtn = document.getElementById('play');
const speedBtn = document.getElementById('speed');
const svgPlay = "<svg viewBox='0 0 22 24'><path d='M8 5v14l11-7z'/></svg>";
const svgPause = "<svg viewBox='0 0 22 24'><path d='M6 19h4V5H6v14zm8-14v14h4V5h-4z'/></svg>";
playBtn.innerHTML = svgPlay;

let frames = 0, fps = 25, startDate = null, playing = false, streamCtrl = null, requestId = 0, step = 1;

function timeLabel(n) {
  if (!startDate) return '日時未同期';
  const d = new Date(startDate.getTime() + n * 1000 / fps);
  return d.getFullYear() + '/' + String(d.getMonth() + 1).padStart(2, '0') + '/' +
         String(d.getDate()).padStart(2, '0') + ' ' +
         String(d.getHours()).padStart(2, '0') + ':' +
         String(d.getMinutes()).padStart(2, '0') + ':' +
         String(d.getSeconds()).padStart(2, '0');
}

function updateUi(n) {
  seek.value = n;
  stamp.textContent = timeLabel(n) + ' [ ' + (n + 1) + ' / ' + frames + ' ]';
}

async function showFrame(n) {
  if (!frames) return;
  n = Math.max(0, Math.min(frames - 1, n | 0));
  updateUi(n);
  const id = ++requestId;
  try {
    const r = await fetch('/frame?file=' + encodeURIComponent(file) + '&n=' + n, { cache: 'no-store' });
    if (!r.ok) throw new Error(await r.text());
    const b = await r.blob();
    if (id !== requestId) return;
    const u = URL.createObjectURL(b);
    const old = img.dataset.url;
    img.src = u;
    img.dataset.url = u;
    if (old) URL.revokeObjectURL(old);
  } catch (e) {
    statusEl.textContent = '読込エラー: ' + e.message;
  }
}

function stop() {
  playing = false;
  if (streamCtrl) {
    streamCtrl.abort();
    streamCtrl = null;
  }
  playBtn.innerHTML = svgPlay;
}

async function startStream() {
  if (!frames) return;
  stop();
  playing = true;
  statusEl.textContent = '';
  playBtn.innerHTML = svgPause;
  const ctrl = new AbortController();
  streamCtrl = ctrl;
  const startF = Number(seek.value);
  const t0 = performance.now();
  let cur = startF;
  try {
    while (playing && cur < frames) {
      const r = await fetch('/frame?file=' + encodeURIComponent(file) + '&n=' + cur, { signal: ctrl.signal, cache: 'no-store' });
      if (!r.ok) throw new Error(await r.text());
      const b = await r.blob();
      if (!playing || streamCtrl !== ctrl) break;
      const u = URL.createObjectURL(b);
      const old = img.dataset.url;
      img.src = u;
      img.dataset.url = u;
      if (old) URL.revokeObjectURL(old);
      updateUi(cur);
      if (cur >= frames - 1) break;
      const elapsed = performance.now() - t0;
      const expected = startF + Math.floor(elapsed * fps * step / 1000);
      if (expected > cur) {
        cur = Math.min(frames - 1, expected);
      } else {
        const nextF = Math.min(frames - 1, cur + step);
        const targetMs = ((nextF - startF) * 1000) / (fps * step);
        const wait = targetMs - (performance.now() - t0);
        if (wait > 1) {
          await new Promise(res => {
            const id = setTimeout(res, wait);
            ctrl.signal.addEventListener('abort', () => { clearTimeout(id); res(); }, { once: true });
          });
        }
        cur = nextF;
      }
    }
  } catch (e) {
    if (e.name !== 'AbortError') statusEl.textContent = '再生エラー: ' + e.message;
  } finally {
    if (streamCtrl === ctrl) {
      playing = false;
      streamCtrl = null;
      playBtn.innerHTML = svgPlay;
    }
  }
}

speedBtn.onclick = () => {
  step = (step === 1) ? 2 : (step === 2) ? 4 : 1;
  speedBtn.textContent = step + 'x';
  if (playing) startStream();
};
playBtn.onclick = () => {
  if (playing) { stop(); return; }
  if (Number(seek.value) >= frames - 1) seek.value = 0;
  startStream();
};
document.getElementById('back10').onclick = () => { stop(); showFrame(Number(seek.value) - 10 * fps); };
document.getElementById('prev').onclick   = () => { stop(); showFrame(Number(seek.value) - 1); };
document.getElementById('next').onclick   = () => { stop(); showFrame(Number(seek.value) + 1); };
document.getElementById('fwd10').onclick  = () => { stop(); showFrame(Number(seek.value) + 10 * fps); };
seek.oninput  = () => { const n = Number(seek.value); stamp.textContent = timeLabel(n) + ' [ ' + (n + 1) + ' / ' + frames + ' ]'; };
seek.onchange = () => { stop(); showFrame(Number(seek.value)); };
document.getElementById('back').onclick = (e) => { e.preventDefault(); stop(); setTimeout(() => { location.href = '/'; }, 30); };
window.addEventListener('pagehide', () => { stop(); if (img.dataset.url) URL.revokeObjectURL(img.dataset.url); });

(async () => {
  try {
    const r = await fetch('/frame?file=' + encodeURIComponent(file) + '&info=1');
    if (!r.ok) throw new Error(await r.text());
    const d = await r.json();
    frames = d.frames;
    fps = d.fps || 25;
    const m1 = file.match(/cam_(\d{4})(\d{2})(\d{2})_(\d{2})(\d{2})(\d{2})/);
    const m2 = file.match(/^(\d{2})(\d{2})(\d{2})_(\d{2})(\d{2})(\d{2})/);
    if (m1) startDate = new Date(+m1[1], +m1[2] - 1, +m1[3], +m1[4], +m1[5], +m1[6]);
    else if (m2) startDate = new Date(2000 + (+m2[1]), +m2[2] - 1, +m2[3], +m2[4], +m2[5], +m2[6]);
    if (!frames) throw new Error('再生可能なフレームがありません');
    seek.max = frames - 1;
    seek.disabled = false;
    await showFrame(0);
  } catch (e) {
    stamp.textContent = '読込失敗: ' + e.message;
  }
})();
</script>
</body>
</html>)rawliteral";

  server.send(200, "text/html; charset=utf-8", html);
}

static uint32_t readU32At(File &f) {
  uint8_t b[4];
  if (sdFileRead(f, b, 4) != 4) return 0;
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

// シーケンシャル再生用キャッシュ（連続再生時に毎回のopen/close・idx1検索を省略）
struct PlaybackCacheIdxEntry {
  uint32_t offset;
  uint32_t size;
};

struct PlaybackCache {
  String file;
  File f;
  uint32_t fileSize = 0;
  uint32_t frameCount = 0;
  uint32_t fps = 25;
  uint32_t idxPos = 0;
  bool hasIdx1 = false;
  PlaybackCacheIdxEntry *idxTable = nullptr;
  uint32_t idxTableCount = 0;
  uint32_t lastFrame = 0;
  uint32_t nextChunkPos = 224;
  uint32_t lastAccessMs = 0;
};
static PlaybackCache pbCache;

static void closePlaybackCache() {
  if (pbCache.f) {
    sdFileClose(pbCache.f);
  }
  if (pbCache.idxTable) {
    free(pbCache.idxTable);
    pbCache.idxTable = nullptr;
  }
  pbCache.idxTableCount = 0;
  pbCache.file = "";
  pbCache.fileSize = 0;
  pbCache.frameCount = 0;
  pbCache.fps = 25;
  pbCache.idxPos = 0;
  pbCache.hasIdx1 = false;
  pbCache.lastFrame = 0;
  pbCache.nextChunkPos = 224;
  pbCache.lastAccessMs = 0;
}

static bool loadPlaybackIdx1ToPsram() {
  if (!pbCache.hasIdx1 || pbCache.frameCount == 0) return false;
  if (pbCache.idxTable) {
    free(pbCache.idxTable);
    pbCache.idxTable = nullptr;
    pbCache.idxTableCount = 0;
  }
  const size_t entryCount = pbCache.frameCount;
  PlaybackCacheIdxEntry *tbl = (PlaybackCacheIdxEntry *)ps_malloc(entryCount * sizeof(PlaybackCacheIdxEntry));
  if (!tbl) {
    Serial.printf("idx1 PSRAM cache alloc failed (%u entries)\n", (unsigned)entryCount);
    return false;
  }
  // 16バイト/フレーム (00dc, flags, offset, size) をチャンク単位で一括読み込み
  static uint8_t rawBuf[4096];  // 256エントリ分
  sdFileSeek(pbCache.f, pbCache.idxPos + 8);
  size_t loaded = 0;
  while (loaded < entryCount) {
    const size_t remain = entryCount - loaded;
    const size_t batch = remain > 256 ? 256 : remain;
    const size_t bytesWant = batch * 16;
    const size_t bytesRead = sdFileRead(pbCache.f, rawBuf, bytesWant);
    if (bytesRead != bytesWant) {
      free(tbl);
      Serial.println("idx1 PSRAM cache read failed; falling back to SD seek");
      return false;
    }
    for (size_t i = 0; i < batch; ++i) {
      const uint8_t *p = rawBuf + i * 16;
      tbl[loaded + i].offset = (uint32_t)p[8] | ((uint32_t)p[9] << 8) |
                               ((uint32_t)p[10] << 16) | ((uint32_t)p[11] << 24);
      tbl[loaded + i].size   = (uint32_t)p[12] | ((uint32_t)p[13] << 8) |
                               ((uint32_t)p[14] << 16) | ((uint32_t)p[15] << 24);
    }
    loaded += batch;
    delay(0);
  }
  pbCache.idxTable = tbl;
  pbCache.idxTableCount = (uint32_t)entryCount;
  Serial.printf("idx1 cached in PSRAM(%u): %u entries (%u KB)\n",
                (unsigned)ESP.getFreePsram(),
                (unsigned)entryCount, (unsigned)((entryCount * sizeof(PlaybackCacheIdxEntry)) / 1024));
  return true;
}

static void handleFrame() {
  if (!checkAuth()) return;
  String file = server.arg("file");
  if (!isSafeAviFilename(file)) {
    server.send(400, "text/plain; charset=utf-8", "Invalid filename");
    return;
  }
  if (file == getCurrentRecordingName()) {
    server.send(409, "text/plain; charset=utf-8", "録画中のファイルは、録画終了後に再生してください。");
    return;
  }

  // 別ファイルまたは未オープンの場合のみ開いてヘッダ・idx1情報をキャッシュ
  if (!pbCache.f || pbCache.file != file) {
    closePlaybackCache();
    File f = sdOpen("/rec/" + file, FILE_READ);
    if (!f) { server.send(404, "text/plain; charset=utf-8", "AVI not found"); return; }
    const uint32_t fileSize = (uint32_t)sdFileSize(f);
    if (fileSize < 224) { sdFileClose(f); server.send(422, "text/plain", "AVI header incomplete"); return; }
    sdFileSeek(f, 32);
    uint32_t usPerFrame = readU32At(f);
    sdFileSeek(f, 48);
    uint32_t frameCount = readU32At(f);
    uint32_t detectedFps = 25;
    if (usPerFrame >= 16666 && usPerFrame <= 1000000) {
      detectedFps = (uint32_t)((1000000ULL + (usPerFrame / 2)) / usPerFrame);
    } else {
      sdFileSeek(f, 132);
      uint32_t rate = readU32At(f);
      if (rate >= 1 && rate <= 60) detectedFps = rate;
    }

    pbCache.file = file;
    pbCache.f = f;
    pbCache.fileSize = fileSize;
    pbCache.frameCount = frameCount;
    pbCache.fps = detectedFps;
    pbCache.hasIdx1 = false;
    pbCache.idxPos = 0;
    pbCache.lastFrame = UINT32_MAX;
    pbCache.nextChunkPos = 224;

    if (frameCount > 0 && frameCount <= (fileSize - 8) / 16) {
      const uint32_t idxPos = fileSize - (8 + frameCount * 16);
      sdFileSeek(pbCache.f, idxPos);
      char id[4];
      if (sdFileRead(pbCache.f, (uint8_t *)id, 4) == 4 && memcmp(id, "idx1", 4) == 0) {
        pbCache.hasIdx1 = true;
        pbCache.idxPos = idxPos;
        loadPlaybackIdx1ToPsram();
      }
    }
  }
  pbCache.lastAccessMs = millis();

  if (server.hasArg("info")) {
    String json = "{\"frames\":" + String(pbCache.frameCount) + ",\"fps\":" + String(pbCache.fps) + "}";
    server.send(200, "application/json; charset=utf-8", json);
    return;
  }
  if (pbCache.frameCount == 0) { server.send(404, "text/plain", "No indexed frames"); return; }

  uint32_t target = (uint32_t)server.arg("n").toInt();
  if (target >= pbCache.frameCount) target = pbCache.frameCount - 1;

  uint32_t jpegPos = 0, jpegSize = 0;

  // 1) 直前フレームの次（n+1）なら、idx1を使わず現在位置からシーケンシャルに読む
  if (pbCache.lastFrame != UINT32_MAX && target == pbCache.lastFrame + 1 &&
      pbCache.nextChunkPos + 8 <= pbCache.fileSize) {
    sdFileSeek(pbCache.f, pbCache.nextChunkPos);
    char chunkId[4];
    if (sdFileRead(pbCache.f, (uint8_t *)chunkId, 4) == 4 &&
        (memcmp(chunkId, "00dc", 4) == 0 || memcmp(chunkId, "00db", 4) == 0)) {
      const uint32_t size = readU32At(pbCache.f);
      if (size > 0 && size <= 120 * 1024 && pbCache.nextChunkPos + 8 + size <= pbCache.fileSize) {
        jpegPos = pbCache.nextChunkPos + 8;
        jpegSize = size;
      }
    }
  }

  // 2) シークバー移動・先頭・フォールバック時は PSRAM idx1 キャッシュ(無ければSD idx1)を使用
  if (jpegPos == 0 && pbCache.idxTable && target < pbCache.idxTableCount) {
    const uint32_t offset = pbCache.idxTable[target].offset;
    const uint32_t size   = pbCache.idxTable[target].size;
    const uint32_t chunkPos = 220 + offset;
    if (size > 0 && size <= 120 * 1024 && chunkPos + 8 + size <= pbCache.idxPos) {
      jpegPos = chunkPos + 8;
      jpegSize = size;
    }
  }
  if (jpegPos == 0 && pbCache.hasIdx1) {
    sdFileSeek(pbCache.f, pbCache.idxPos + 8 + target * 16 + 8);
    const uint32_t offset = readU32At(pbCache.f);
    const uint32_t size = readU32At(pbCache.f);
    const uint32_t chunkPos = 220 + offset;
    if (size > 0 && size <= 120 * 1024 && chunkPos + 8 + size <= pbCache.idxPos) {
      sdFileSeek(pbCache.f, chunkPos);
      char chunkId[4];
      if (sdFileRead(pbCache.f, (uint8_t *)chunkId, 4) == 4 &&
          (memcmp(chunkId, "00dc", 4) == 0 || memcmp(chunkId, "00db", 4) == 0)) {
        const uint32_t actualSize = readU32At(pbCache.f);
        if (actualSize == size) {
          jpegPos = chunkPos + 8;
          jpegSize = size;
        }
      }
    }
  }

  // 3) idx1が無い場合（電源断ファイル等）はチャンク走査
  if (jpegPos == 0) {
    uint32_t pos = 224, index = 0;
    while (pos + 8 <= pbCache.fileSize) {
      sdFileSeek(pbCache.f, pos);
      char id[4];
      if (sdFileRead(pbCache.f, (uint8_t *)id, 4) != 4) break;
      const uint32_t size = readU32At(pbCache.f);
      if (memcmp(id, "idx1", 4) == 0 || size == 0 || size > 120 * 1024 || pos + 8 + size > pbCache.fileSize) break;
      if (memcmp(id, "00dc", 4) == 0 || memcmp(id, "00db", 4) == 0) {
        if (index == target) { jpegPos = pos + 8; jpegSize = size; break; }
        ++index;
      }
      pos += 8 + size + (size & 1);
    }
  }

  if (jpegPos == 0 || jpegSize == 0) { server.send(404, "text/plain", "Frame not found"); return; }

  // 次フレーム用の位置を記憶
  pbCache.lastFrame = target;
  pbCache.nextChunkPos = jpegPos + jpegSize + (jpegSize & 1);

  sdFileSeek(pbCache.f, jpegPos);
  server.setContentLength(jpegSize);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "image/jpeg", "");
  WiFiClient client = server.client();
  client.setNoDelay(true);  // 遅延ACK待ちを回避
  static uint8_t buffer[16384];
  uint32_t remaining = jpegSize;
  while (remaining && client.connected()) {
    size_t want = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
    size_t n = sdFileRead(pbCache.f, buffer, want);
    if (!n) break;
    size_t sent = 0;
    while (sent < n && client.connected()) {
      size_t w = client.write(buffer + sent, n - sent);
      if (!w) { delay(1); continue; }
      sent += w;
    }
    remaining -= n;
    delay(0);
  }
}


static void handleStream() {
  if (!checkAuth()) return;
  String file = server.arg("file");
  if (!isSafeAviFilename(file)) {
    server.send(400, "text/plain; charset=utf-8", "Invalid filename");
    return;
  }
  if (file == getCurrentRecordingName()) {
    server.send(409, "text/plain; charset=utf-8", "録画中のファイルは、録画終了後に再生してください。");
    return;
  }

  // 未オープンまたは別ファイルならキャッシュを開く
  if (!pbCache.f || pbCache.file != file) {
    closePlaybackCache();
    File f = sdOpen("/rec/" + file, FILE_READ);
    if (!f) { server.send(404, "text/plain; charset=utf-8", "AVI not found"); return; }
    const uint32_t fileSize = (uint32_t)sdFileSize(f);
    if (fileSize < 224) { sdFileClose(f); server.send(422, "text/plain", "AVI header incomplete"); return; }
    sdFileSeek(f, 32);
    uint32_t usPerFrame = readU32At(f);
    sdFileSeek(f, 48);
    uint32_t frameCount = readU32At(f);
    uint32_t detectedFps = 25;
    if (usPerFrame >= 16666 && usPerFrame <= 1000000) {
      detectedFps = (uint32_t)((1000000ULL + (usPerFrame / 2)) / usPerFrame);
    } else {
      sdFileSeek(f, 132);
      uint32_t rate = readU32At(f);
      if (rate >= 1 && rate <= 60) detectedFps = rate;
    }

    pbCache.file = file;
    pbCache.f = f;
    pbCache.fileSize = fileSize;
    pbCache.frameCount = frameCount;
    pbCache.fps = detectedFps;
    pbCache.hasIdx1 = false;
    pbCache.idxPos = 0;
    pbCache.lastFrame = UINT32_MAX;
    pbCache.nextChunkPos = 224;

    if (frameCount > 0 && frameCount <= (fileSize - 8) / 16) {
      const uint32_t idxPos = fileSize - (8 + frameCount * 16);
      sdFileSeek(pbCache.f, idxPos);
      char id[4];
      if (sdFileRead(pbCache.f, (uint8_t *)id, 4) == 4 && memcmp(id, "idx1", 4) == 0) {
        pbCache.hasIdx1 = true;
        pbCache.idxPos = idxPos;
        loadPlaybackIdx1ToPsram();
      }
    }
  }
  if (pbCache.frameCount == 0) { server.send(404, "text/plain", "No indexed frames"); return; }

  uint32_t cur = (uint32_t)server.arg("start").toInt();
  if (cur >= pbCache.frameCount) cur = pbCache.frameCount - 1;
  uint32_t step = (uint32_t)server.arg("step").toInt();
  if (step < 1) step = 1;
  if (step > 8) step = 8;

  WiFiClient client = server.client();
  client.setNoDelay(true);
  client.print("HTTP/1.1 200 OK\r\n"
               "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
               "Cache-Control: no-store, no-cache, must-revalidate\r\n"
               "Connection: close\r\n\r\n");

  static uint8_t buffer[16384];
  char hdr[160];
  const uint32_t startFrame = cur;
  const uint32_t streamStartMs = millis();
  const uint32_t fps = (pbCache.fps >= 1 && pbCache.fps <= 60) ? pbCache.fps : 25;

  while (cur < pbCache.frameCount && client.connected()) {
    uint32_t jpegPos = 0, jpegSize = 0;

    // 1) PSRAM idx1 キャッシュがあれば、seek/ヘッダ確認なしで即座にJPEG位置を取得
    if (pbCache.idxTable && cur < pbCache.idxTableCount) {
      const uint32_t offset = pbCache.idxTable[cur].offset;
      const uint32_t size   = pbCache.idxTable[cur].size;
      const uint32_t chunkPos = 220 + offset;
      if (size > 0 && size <= 120 * 1024 && chunkPos + 8 + size <= pbCache.idxPos) {
        jpegPos = chunkPos + 8;
        jpegSize = size;
      }
    }

    // 2) キャッシュがない場合のシーケンシャル読み
    if (jpegPos == 0 && pbCache.lastFrame != UINT32_MAX && cur == pbCache.lastFrame + 1 &&
        pbCache.nextChunkPos + 8 <= pbCache.fileSize) {
      sdFileSeek(pbCache.f, pbCache.nextChunkPos);
      char chunkId[4];
      if (sdFileRead(pbCache.f, (uint8_t *)chunkId, 4) == 4 &&
          (memcmp(chunkId, "00dc", 4) == 0 || memcmp(chunkId, "00db", 4) == 0)) {
        const uint32_t size = readU32At(pbCache.f);
        if (size > 0 && size <= 120 * 1024 && pbCache.nextChunkPos + 8 + size <= pbCache.fileSize) {
          jpegPos = pbCache.nextChunkPos + 8;
          jpegSize = size;
        }
      }
    }

    // 3) フォールバック：SD上の idx1 を直接参照
    if (jpegPos == 0 && pbCache.hasIdx1) {
      sdFileSeek(pbCache.f, pbCache.idxPos + 8 + cur * 16 + 8);
      const uint32_t offset = readU32At(pbCache.f);
      const uint32_t size = readU32At(pbCache.f);
      const uint32_t chunkPos = 220 + offset;
      if (size > 0 && size <= 120 * 1024 && chunkPos + 8 + size <= pbCache.idxPos) {
        sdFileSeek(pbCache.f, chunkPos);
        char chunkId[4];
        if (sdFileRead(pbCache.f, (uint8_t *)chunkId, 4) == 4 &&
            (memcmp(chunkId, "00dc", 4) == 0 || memcmp(chunkId, "00db", 4) == 0)) {
          const uint32_t actualSize = readU32At(pbCache.f);
          if (actualSize == size) {
            jpegPos = chunkPos + 8;
            jpegSize = size;
          }
        }
      }
    }

    if (jpegPos == 0 || jpegSize == 0) {
      cur += step;
      continue;
    }

    pbCache.lastFrame = cur;
    pbCache.nextChunkPos = jpegPos + jpegSize + (jpegSize & 1);
    pbCache.lastAccessMs = millis();

    int hdrLen = snprintf(hdr, sizeof(hdr),
                          "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\nX-Frame: %u\r\n\r\n",
                          (unsigned)jpegSize, (unsigned)cur);
    if (client.write((const uint8_t *)hdr, hdrLen) == 0) break;

    sdFileSeek(pbCache.f, jpegPos);
    uint32_t remaining = jpegSize;
    bool ok = true;
    while (remaining && client.connected()) {
      size_t want = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
      size_t n = sdFileRead(pbCache.f, buffer, want);
      if (!n) { ok = false; break; }
      size_t sent = 0;
      while (sent < n && client.connected()) {
        size_t w = client.write(buffer + sent, n - sent);
        if (!w) { delay(1); continue; }
        sent += w;
      }
      remaining -= n;
      delay(0);
    }
    if (!ok || !client.connected()) break;
    if (client.write((const uint8_t *)"\r\n", 2) == 0) break;

    if (cur >= pbCache.frameCount - 1) break;

    // 絶対時間同期：経過時間 × fps × step から本来表示すべきフレーム番号を算出
    const uint32_t elapsedMs = millis() - streamStartMs;
    const uint32_t expectedFrame = startFrame + (uint32_t)(((uint64_t)elapsedMs * fps * step) / 1000ULL);
    if (expectedFrame > cur) {
      // 遅れている場合は待たずに追い付く
      cur = (expectedFrame < pbCache.frameCount) ? expectedFrame : (pbCache.frameCount - 1);
    } else {
      // 進んでいる場合は次のステップ時刻まで1ms刻みで切断チェックしつつ待機
      const uint32_t nextFrame = (cur + step < pbCache.frameCount) ? (cur + step) : (pbCache.frameCount - 1);
      const uint32_t deltaFrames = nextFrame - startFrame;
      const uint32_t targetMs = streamStartMs + (uint32_t)(((uint64_t)deltaFrames * 1000ULL) / (fps * step));
      while ((int32_t)(millis() - targetMs) < 0 && client.connected()) {
        delay(1);
      }
      cur = nextFrame;
    }
  }
}

static void handleDownload() {
  if (!checkAuth()) return;
  String file = server.arg("file");
  if (file.indexOf("..") >= 0 || file.indexOf('/') >= 0) {
    server.send(400, "text/plain", "Invalid filename");
    return;
  }
  String path = "/rec/" + file;
  if (!sdExists(path)) {
    server.send(404, "text/plain", "Not found");
    return;
  }
  File f = sdOpen(path, FILE_READ);
  if (!f) {
    server.send(500, "text/plain", "Open failed");
    return;
  }

  const size_t fileSize = sdFileSize(f);
  server.sendHeader("Content-Disposition", "attachment; filename=\"" + file + "\"");
  server.setContentLength(fileSize);
  server.send(200, "video/x-msvideo", "");

  WiFiClient client = server.client();
  client.setNoDelay(true);  // Nagleアルゴリズム無効化（遅延ACK待ちを回避）

  static uint8_t buffer[32768];  // SD読み込みを32KBに拡大してSdAccessGuard回数を半減
  size_t remaining = fileSize;
  uint32_t lastProgress = millis();

  while (remaining > 0 && client.connected()) {
    size_t toRead = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
    size_t nRead = sdFileRead(f, buffer, toRead);
    if (nRead == 0) break;

    size_t sent = 0;
    while (sent < nRead && client.connected()) {
      const size_t left = nRead - sent;
      const size_t requested = left > 4096 ? 4096 : left;
      size_t nSent = client.write(buffer + sent, requested);
      if (nSent > 0) {
        sent += nSent;
        lastProgress = millis();
      } else {
        if (millis() - lastProgress > 1500) break;
        delay(1);
      }
    }

    remaining -= sent;
    if (sent < nRead) break;
    delay(0);
  }

  sdFileClose(f);
}

static void handleSdReadTest() {
  if (!checkAuth()) return;
  if (!sdInitialized) {
    server.send(503, "text/plain; charset=utf-8", "SD card is not initialized");
    return;
  }

  if (isRecording || getCurrentRecordingName() != "---") {
    server.send(409, "text/plain; charset=utf-8",
                "録画中または録画ファイル確定中です。REC SAVEDの表示後に再実行してください。");
    return;
  }

  String file = server.arg("file");
  if (file.length() == 0 || file.indexOf("..") >= 0 ||
      file.indexOf('/') >= 0 || file.indexOf('\\') >= 0 || !file.endsWith(".avi")) {
    server.send(400, "text/plain; charset=utf-8", "Invalid AVI filename");
    return;
  }

  String path = "/rec/" + file;
  File f = sdOpen(path, FILE_READ);
  if (!f) {
    server.send(404, "text/plain; charset=utf-8", "AVI file not found");
    return;
  }

  const uint64_t expectedBytes = sdFileSize(f);
  uint64_t totalRead = 0;
  uint8_t buffer[4096];
  const uint32_t startedAt = millis();
  bool readError = false;

  while (totalRead < expectedBytes) {
    size_t want = (expectedBytes - totalRead < sizeof(buffer))
                    ? (size_t)(expectedBytes - totalRead) : sizeof(buffer);
    size_t n = sdFileRead(f, buffer, want);
    if (n == 0) {
      readError = true;
      break;
    }
    totalRead += n;
    delay(0);
  }

  const uint32_t elapsedMs = (uint32_t)(millis() - startedAt);
  sdFileClose(f);

  if (readError || totalRead != expectedBytes) {
    String msg = "SD read error\nfile=" + file + "\nread=" + String((unsigned long)totalRead) +
                 "\nexpected=" + String((unsigned long)expectedBytes);
    server.send(500, "text/plain; charset=utf-8", msg);
    return;
  }

  const uint32_t safeElapsedMs = elapsedMs ? elapsedMs : 1;
  const double kbPerSec = ((double)totalRead * 1000.0) / ((double)safeElapsedMs * 1024.0);
  const double mbPerSec = ((double)totalRead * 1000.0) / ((double)safeElapsedMs * 1024.0 * 1024.0);

  String result = "SD READ TEST OK\n";
  result += "file=" + file + "\n";
  result += "bytes=" + String((unsigned long)totalRead) + "\n";
  result += "elapsed_ms=" + String(elapsedMs) + "\n";
  result += "speed_kib_per_sec=" + String(kbPerSec, 1) + "\n";
  result += "speed_mib_per_sec=" + String(mbPerSec, 3) + "\n";
  result += "recording=stopped\n";
  server.send(200, "text/plain; charset=utf-8", result);
}

static void handleDelete() {
  if (!checkAuth()) return;
  String file = server.arg("file");
  if (file.indexOf("..") >= 0 || file.indexOf('/') >= 0) {
    server.send(400, "text/plain", "Invalid filename");
    return;
  }
  String path = "/rec/" + file;
  if (path == "/rec/" + getCurrentRecordingName()) {
    server.send(409, "text/plain", "Cannot delete active recording");
    return;
  }
  if (pbCache.file == file) closePlaybackCache();
  { SdAccessGuard deleteGuard;
    if (deleteGuard.locked() && sdExists(path)) {
      sdRemove(path);
      updateFreeSpaceCache();
    }
  }
  server.sendHeader("Location", "/");
  server.send(302, "text/plain", "");
}

static void handleCaptureControl() {
  if (!checkAuth()) return;

  String action = server.arg("action");
  if (action == "pause" && isRecording) {
    server.send(409, "text/plain; charset=utf-8", "Stop recording and wait for REC SAVED before pausing camera capture");
    return;
  }
  if (action == "pause") {
    cameraPauseRequested = true;
  } else if (action == "resume") {
    cameraPauseRequested = false;
  } else if (action != "status") {
    server.send(400, "text/plain; charset=utf-8", "Use action=pause, resume, or status");
    return;
  }

  const uint32_t start = millis();
  while (millis() - start < 3000) {
    if (action == "status") break;
    if ((action == "pause" && cameraIsPaused) ||
        (action == "resume" && !cameraIsPaused)) break;
    delay(10);
  }

  const bool reached = (action == "status") ||
                       (action == "pause" && cameraIsPaused) ||
                       (action == "resume" && !cameraIsPaused);
  String body = String("camera=") + (cameraIsPaused ? "PAUSED" : "RUNNING") +
                "\nrequested=" + (cameraPauseRequested ? "PAUSE" : "RUN") +
                "\nack=" + (reached ? "OK" : "TIMEOUT");
  server.send(reached ? 200 : 504, "text/plain; charset=utf-8", body);
}

static void handleWifiSave() {
  if (!checkAuth()) return;
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");

  Preferences p;
  p.begin("cam_wifi", false);
  p.putString("ssid", ssid);
  if (pass.length() > 0) {
    p.putString("pass", pass);
  }
  p.end();

  server.send(200, "text/html", "<meta charset='UTF-8'>保存しました。再起動します...");
  delay(1000);
  ESP.restart();
}

void setupWebRoutes() {
  server.on("/",         HTTP_GET,  handleRoot);
  server.on("/snap",     HTTP_GET,  handleSnap);
  server.on("/rec",      HTTP_GET,  handleRecControl);
  server.on("/res",      HTTP_GET,  handleSetResolution);
  server.on("/play",     HTTP_GET,  handlePlay);
  server.on("/frame",    HTTP_GET,  handleFrame);
  server.on("/stream",   HTTP_GET,  handleStream);
  server.on("/download", HTTP_GET,  handleDownload);
  server.on("/sdtest",   HTTP_GET,  handleSdReadTest);
  server.on("/capture",  HTTP_GET,  handleCaptureControl);
  server.on("/delete",   HTTP_POST, handleDelete);
  server.on("/wifi",     HTTP_POST, handleWifiSave);
  server.begin();
}

// ==========================================
// ポート81: motionEye 用 MJPEG ストリームサーバー
// ==========================================
static WiFiServer mjpegServer(81);

static void mjpegStreamTask(void *param) {
  mjpegServer.begin();
  Serial.println("MJPEG Stream Server started on port 81 (/mjpeg)");

  uint8_t *streamBuf = (uint8_t *)ps_malloc(LIVE_FRAME_MAX);
  if (!streamBuf) {
    Serial.println("MJPEG streamBuf PSRAM alloc failed");
    vTaskDelete(nullptr);
    return;
  }

  for (;;) {
    WiFiClient client = mjpegServer.available();
    if (!client) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    client.setNoDelay(true);
    // リクエストラインとヘッダを読み飛ばす（簡易パース）
    String reqLine = client.readStringUntil('\n');
    while (client.connected()) {
      String line = client.readStringUntil('\n');
      if (line == "\r" || line.length() == 0) break;
    }

    if (reqLine.indexOf("GET /mjpeg") < 0) {
      client.print("HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\n");
      client.stop();
      continue;
    }

    // 同一LAN内運用前提でBasic認証なし配信
    client.print(
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
      "Cache-Control: no-store, no-cache, must-revalidate\r\n"
      "Connection: close\r\n\r\n"
    );

    char hdr[128];
    uint32_t lastSendMs = 0;
    while (client.connected()) {
      const uint32_t now = millis();
      // 過度な帯域消費を防ぐため最大約 15 fps (66ms間隔) に調整
      if (now - lastSendMs < 66) {
        vTaskDelay(pdMS_TO_TICKS(5));
        continue;
      }

      size_t len = 0;
      if (liveLatestBuf && liveCacheMutex &&
          xSemaphoreTake(liveCacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        len = liveLatestLen;
        if (len > 0 && len <= LIVE_FRAME_MAX) {
          memcpy(streamBuf, liveLatestBuf, len);
        }
        xSemaphoreGive(liveCacheMutex);
      }

      if (len == 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }

      int hdrLen = snprintf(hdr, sizeof(hdr),
                            "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                            (unsigned)len);
      if (client.write((const uint8_t *)hdr, hdrLen) == 0) break;

      size_t sent = 0;
      while (sent < len && client.connected()) {
        size_t chunk = (len - sent > 4096) ? 4096 : (len - sent);
        size_t n = client.write(streamBuf + sent, chunk);
        if (n == 0) break;
        sent += n;
        delay(0);
      }
      if (sent < len) break;
      if (client.write((const uint8_t *)"\r\n", 2) == 0) break;

      lastSendMs = now;
    }

    client.stop();
  }
}

void startMjpegStreamServer() {
  xTaskCreatePinnedToCore(mjpegStreamTask, "mjpegStream", 6144, nullptr, 1, nullptr, 0);
}
