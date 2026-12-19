#include "device/transfers.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <mbedtls/sha256.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include "core/bulk.h"
#include "core/rxstats.h"
#include "core/protocol.h"
#include "device/ble_link.h"
#include "ui/mapdecode.h"

namespace monav::device::transfers {
namespace {

constexpr int kMapMaxSide = 1024;
constexpr size_t kMapJpgMax = 1024 * 1024;
constexpr size_t kRouteMax = 64 * 1024;
// The phone keeps at most 32 KiB beyond the last `got` in flight, and `got` comes every 16 KiB
// written: 40 KiB of ring always hold what can arrive.
constexpr size_t kRingSize = 40 * 1024;
constexpr size_t kWriteChunk = 4096;
constexpr uint32_t kFailedShowMs = 6000;
// From `done` to the restart: time for `done` to go out (one connection event) and the log to drain.
constexpr uint64_t kRestartDelayUs = 600 * 1000;

using Phase = Frame::Update::Phase;

portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
std::atomic<bool> s_authorized{false};
TaskHandle_t s_worker = nullptr;

// --- Outgoing control messages (sent by the worker; the NimBLE task only queues them) ---
struct Out {
  char json[112];
  uint16_t len;
};
QueueHandle_t s_out = nullptr;

void queueOut(const char* json, size_t len) {
  if (s_out == nullptr) return;
  Out o;
  if (len >= sizeof(o.json)) len = sizeof(o.json) - 1;
  memcpy(o.json, json, len);
  o.json[len] = 0;
  o.len = static_cast<uint16_t>(len);
  xQueueSend(s_out, &o, 0);
  if (s_worker) xTaskNotifyGive(s_worker);
}

// Acknowledgements and resend requests for map and route bytes go out straight from the BLE task
// that took the bytes: through the worker they waited for core 0's drawing, and the phone's 32 KiB
// window made every late `got` a pause in the transfer.
void sendGotNow(int id, uint32_t got) {
  char buf[64];
  const size_t n = proto::buildBulkGot(buf, sizeof(buf), id, got);
  ble::send(buf, n);
}

void sendFromNow(int id, uint32_t from) {
  char buf[64];
  const size_t n = proto::buildBulkFrom(buf, sizeof(buf), id, from);
  ble::send(buf, n);
}

void queueState(const char* kind, const char* state, int id, const char* err = nullptr) {
  char buf[112];
  queueOut(buf, proto::buildTransferState(buf, sizeof(buf), kind, state, id, err));
}

// --- Map ----------------------------------------------------------------------------------------

uint16_t* s_mapBuf[2] = {nullptr, nullptr};
int s_front = 0;          // UI task
MapImage s_frontImg;      // UI task
bool s_haveFront = false; // UI task

struct MapJob {
  uint8_t* jpg = nullptr;
  size_t len = 0;
  int w = 0, h = 0;
  double lat = 0, lon = 0;
  float mpp = 0;
  uint8_t id = 0;
  char attr[40] = {0};
};

// Receiving (NimBLE task).
bulk::Slot s_mapSlot;
MapJob s_mapRx;
// Received, waiting for the worker (under s_lock).
MapJob s_job;
bool s_jobPending = false;
// Decoded into the spare buffer, waiting for the UI task to swap it in.
std::atomic<bool> s_swapPending{false};
MapImage s_backImg;

// --- Route --------------------------------------------------------------------------------------

bulk::Slot s_routeSlot;
uint8_t* s_routeRx = nullptr;
double s_routeRxLat = 0, s_routeRxLon = 0;
// Received, waiting for the UI task (under s_lock).
int16_t* s_routeNew = nullptr;
RouteLine s_routeNewLine;
bool s_routeClear = false;
// Current (UI task).
int16_t* s_routeCur = nullptr;
RouteLine s_routeLine;
bool s_haveRoute = false;

// --- Picture for the photo theme ------------------------------------------------------------------
//
// Kept in the flash's data partition (unused otherwise): a 16-byte header — magic, JPEG length —
// and the JPEG after it. The header is written last, so a write cut short leaves no picture.

constexpr size_t kWallJpgMax = 256 * 1024;
constexpr uint32_t kWallMagic = 0x50574E4D;  // "MNWP"
constexpr size_t kWallHeader = 16;
constexpr size_t kSector = 4096;
const esp_partition_t* s_wallPart = nullptr;
uint16_t* s_wallBuf[2] = {nullptr, nullptr};
int s_wallFront = 0;         // UI task (the worker reads it only while no swap is pending)
Wallpaper s_wallImg;         // UI task
bool s_haveWall = false;     // UI task
std::atomic<bool> s_wallStored{false};
std::atomic<bool> s_wallSwap{false};  // decoded into the back buffer: the UI takes it
std::atomic<bool> s_wallDrop{false};  // cleared: the UI drops it
std::atomic<bool> s_imgClear{false};  // the phone asked to clear it: the worker erases
// Receiving (NimBLE task).
bulk::Slot s_imgSlot;
uint8_t* s_imgRx = nullptr;
// Received, waiting for the worker (under s_lock).
uint8_t* s_imgJob = nullptr;
size_t s_imgJobLen = 0;
uint8_t s_imgJobId = 0;

// --- App icons for the iPhone's notifications (0.2.11) ---------------------------------------------
//
// Decoded into a small cache in PSRAM, least recently shown out first. The worker never overwrites
// the slot the UI showed last; the UI looks icons up by bundle id under s_lock.
//
// Each cache slot is also kept in the flash's data partition (0.2.15), behind the photo theme's
// picture: the board loses power with the car, and without it every drive began with letters
// instead of icons. A slot: one sector of header (magic, JPEG length, bundle id), then the JPEG.
// The header is erased first and written last, so a write cut short leaves no icon.

constexpr int kIcons = 12;
constexpr size_t kIconJpgMax = 64 * 1024;
constexpr uint32_t kIconMagic = 0x43494E4D;  // "MNIC"
constexpr size_t kIconBase = 0x50000;        // past the picture (256 KiB + its header)
constexpr size_t kIconStride = 4096 + kIconJpgMax;
constexpr size_t kIconPx = static_cast<size_t>(AppIcon::kSize) * AppIcon::kSize;
struct IconSlot {
  char app[64];
  uint16_t* px;
  uint32_t used;
  bool ready;
};
IconSlot s_icons[kIcons];   // under s_lock (px contents: worker, while not ready)
int s_iconShown = -1;       // under s_lock
uint32_t s_iconClock = 0;   // under s_lock
uint16_t* s_iconTmp = nullptr;
AppIcon s_iconView;         // UI task
// Receiving (NimBLE task).
bulk::Slot s_iconSlot;
uint8_t* s_iconRx = nullptr;
char s_iconRxApp[64] = {0};
// Received, waiting for the worker (under s_lock).
uint8_t* s_iconJob = nullptr;
size_t s_iconJobLen = 0;
uint8_t s_iconJobId = 0;
char s_iconJobApp[64] = {0};

// --- Firmware update ------------------------------------------------------------------------------

struct Cmd {
  enum Kind : uint8_t { OtaBegin, OtaEnd, OtaAbort, Disconnected } kind;
  uint8_t id;
  uint32_t size;
  char sha[65];
  char version[24];
};
QueueHandle_t s_cmds = nullptr;

bulk::Slot s_otaSlot;  // offered on the NimBLE task, acknowledged on the worker: under s_lock
uint8_t* s_ring = nullptr;  // PSRAM: the flash writes go through s_wbuf (internal) anyway
std::atomic<uint32_t> s_ringHead{0};  // bytes put in (NimBLE task)
std::atomic<uint32_t> s_ringTail{0};  // bytes taken out (worker)

// Worker only.
bool s_otaActive = false;
uint8_t s_otaId = 0;
uint32_t s_otaSize = 0;
uint32_t s_otaStored = 0;
bool s_otaEndWanted = false;
esp_ota_handle_t s_otaHandle = 0;
const esp_partition_t* s_otaPart = nullptr;
mbedtls_sha256_context s_sha;
char s_otaShaHex[65] = {0};
uint8_t s_wbuf[kWriteChunk];
size_t s_wfill = 0;

// The restart into a new firmware is an esp_timer one-shot: it fires on the esp_timer task whatever
// the worker or the link are doing. (It used to be the worker's job after a Serial.flush(), which
// never returns without a USB host reading the port: in the car the glass stayed on "Neustart …".)
esp_timer_handle_t s_restartTimer = nullptr;
std::atomic<bool> s_restartPending{false};

void restartNow(void*) { esp_restart(); }

void feedWatchdog() { esp_task_wdt_reset(); }

// The screen's view of it (under s_lock).
Frame::Update s_update;
uint64_t s_failedAt = 0;

void setUpdate(Phase phase, float progress, const char* version = nullptr, const char* error = nullptr) {
  portENTER_CRITICAL(&s_lock);
  s_update.phase = phase;
  s_update.progress = progress;
  if (version) snprintf(s_update.version, sizeof(s_update.version), "%s", version);
  if (error) snprintf(s_update.error, sizeof(s_update.error), "%s", error);
  if (phase == Phase::Failed) s_failedAt = millis();
  portEXIT_CRITICAL(&s_lock);
}

void closeOtaSlot() {
  portENTER_CRITICAL(&s_lock);
  s_otaSlot.close();
  portEXIT_CRITICAL(&s_lock);
}

void otaFail(const char* err, bool show = true) {
  Serial.printf("ota: failed - %s\n", err);
  if (s_otaActive) esp_ota_abort(s_otaHandle);
  mbedtls_sha256_free(&s_sha);
  s_otaActive = false;
  closeOtaSlot();
  queueState("ota", "error", s_otaId, err);
  if (show) {
    setUpdate(Phase::Failed, 0, nullptr, err);
  } else {
    setUpdate(Phase::None, 0);
  }
}

void otaBegin(const Cmd& c) {
  if (s_ring == nullptr) {
    queueState("ota", "error", c.id, "no memory");
    return;
  }
  if (s_otaActive) {
    // A new transfer of the same kind replaces the running one.
    esp_ota_abort(s_otaHandle);
    mbedtls_sha256_free(&s_sha);
    s_otaActive = false;
    setUpdate(Phase::None, 0);
  }
  s_otaId = c.id;
  s_otaPart = esp_ota_get_next_update_partition(nullptr);
  if (s_otaPart == nullptr) {
    queueState("ota", "error", c.id, "no update partition");
    return;
  }
  if (c.size == 0 || c.size > s_otaPart->size) {
    queueState("ota", "error", c.id, "size");
    return;
  }
  if (strlen(c.sha) != 64) {
    queueState("ota", "error", c.id, "sha256 missing");
    return;
  }
  // Sequential writes: the partition is erased sector by sector as the bytes come, so begin
  // answers at once and BLE never waits seconds for one big erase.
  const esp_err_t err = esp_ota_begin(s_otaPart, OTA_WITH_SEQUENTIAL_WRITES, &s_otaHandle);
  if (err != ESP_OK) {
    char e[64];
    snprintf(e, sizeof(e), "begin %s", esp_err_to_name(err));
    queueState("ota", "error", c.id, e);
    return;
  }
  mbedtls_sha256_init(&s_sha);
  mbedtls_sha256_starts_ret(&s_sha, 0);
  snprintf(s_otaShaHex, sizeof(s_otaShaHex), "%s", c.sha);
  s_otaSize = c.size;
  s_otaStored = 0;
  s_wfill = 0;
  s_otaEndWanted = false;
  s_ringHead.store(0);
  s_ringTail.store(0);
  portENTER_CRITICAL(&s_lock);
  s_otaSlot.begin(c.id, c.size);
  portEXIT_CRITICAL(&s_lock);
  s_otaActive = true;
  setUpdate(Phase::Receiving, 0, c.version, "");
  Serial.printf("ota: %u bytes of %s into %s\n", static_cast<unsigned>(c.size), c.version, s_otaPart->label);
  queueState("ota", "ready", c.id);
}

void otaFinish() {
  setUpdate(Phase::Verifying, 1.0f);
  uint8_t digest[32];
  mbedtls_sha256_finish_ret(&s_sha, digest);
  mbedtls_sha256_free(&s_sha);
  char hex[65];
  for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
  if (strcasecmp(hex, s_otaShaHex) != 0) {
    Serial.printf("ota: sha256 %s, expected %s\n", hex, s_otaShaHex);
    esp_ota_abort(s_otaHandle);
    s_otaActive = false;
    closeOtaSlot();
    queueState("ota", "error", s_otaId, "sha256 mismatch");
    setUpdate(Phase::Failed, 0, nullptr, "SHA-256");
    return;
  }
  esp_err_t err = esp_ota_end(s_otaHandle);  // checks the image itself
  s_otaActive = false;
  closeOtaSlot();
  if (err != ESP_OK) {
    queueState("ota", "error", s_otaId, "invalid image");
    setUpdate(Phase::Failed, 0, nullptr, esp_err_to_name(err));
    return;
  }
  err = esp_ota_set_boot_partition(s_otaPart);
  if (err != ESP_OK) {
    queueState("ota", "error", s_otaId, "boot partition");
    setUpdate(Phase::Failed, 0, nullptr, esp_err_to_name(err));
    return;
  }
  setUpdate(Phase::Restarting, 1.0f);
  s_restartPending.store(true);
  // Armed before `done` goes out: nothing from here on can keep the old firmware running.
  if (s_restartTimer == nullptr || esp_timer_start_once(s_restartTimer, kRestartDelayUs) != ESP_OK) {
    Serial.println("ota: no restart timer - restarting at once");
    esp_restart();
  }
  Serial.printf("ota: done, booting %s in %u ms\n", s_otaPart->label, static_cast<unsigned>(kRestartDelayUs / 1000));
  char buf[64];
  ble::send(buf, proto::buildTransferState(buf, sizeof(buf), "ota", "done", s_otaId));
}

/** Moves firmware bytes from the ring into flash, 4 KiB at a time; acknowledges what is written. */
void otaPump() {
  if (!s_otaActive) return;
  for (;;) {
    const uint32_t head = s_ringHead.load(std::memory_order_acquire);
    uint32_t tail = s_ringTail.load(std::memory_order_relaxed);
    const uint32_t avail = head - tail;
    const bool last = s_otaStored + s_wfill == s_otaSize;
    if (avail == 0 && !(last && s_wfill > 0)) break;
    size_t n = kWriteChunk - s_wfill;
    if (n > avail) n = avail;
    const size_t at = tail % kRingSize;
    const size_t first = n < kRingSize - at ? n : kRingSize - at;
    memcpy(s_wbuf + s_wfill, s_ring + at, first);
    if (n > first) memcpy(s_wbuf + s_wfill + first, s_ring, n - first);
    s_ringTail.store(tail + n, std::memory_order_release);
    s_wfill += n;
    if (s_wfill == kWriteChunk || s_otaStored + s_wfill == s_otaSize) {
      const esp_err_t err = esp_ota_write(s_otaHandle, s_wbuf, s_wfill);
      if (err != ESP_OK) {
        otaFail("flash write");
        return;
      }
      mbedtls_sha256_update_ret(&s_sha, s_wbuf, s_wfill);
      s_otaStored += s_wfill;
      s_wfill = 0;
      uint32_t ack = 0;
      portENTER_CRITICAL(&s_lock);
      const bool due = s_otaSlot.stored(s_otaStored, ack);
      portEXIT_CRITICAL(&s_lock);
      if (due) {
        char buf[64];
        ble::send(buf, proto::buildBulkGot(buf, sizeof(buf), s_otaId, ack));
      }
      setUpdate(Phase::Receiving, static_cast<float>(s_otaStored) / static_cast<float>(s_otaSize));
    }
  }
  if (s_otaEndWanted && s_otaStored == s_otaSize) otaFinish();
}

void handleCmd(const Cmd& c) {
  if (s_restartPending.load()) return;  // the new firmware boots in a moment
  switch (c.kind) {
    case Cmd::OtaBegin:
      otaBegin(c);
      break;
    case Cmd::OtaEnd:
      if (!s_otaActive || c.id != s_otaId) {
        queueState("ota", "error", c.id, "no transfer");
        break;
      }
      s_otaEndWanted = true;
      otaPump();
      if (s_otaActive && s_otaStored != s_otaSize) {
        // The phone only ends after the last `got`: anything missing now is lost.
        char e[48];
        snprintf(e, sizeof(e), "incomplete %u/%u", static_cast<unsigned>(s_otaStored), static_cast<unsigned>(s_otaSize));
        otaFail(e);
      }
      break;
    case Cmd::OtaAbort:
      if (s_otaActive && c.id == s_otaId) otaFail("aborted", false);
      break;
    case Cmd::Disconnected:
      if (s_otaActive) otaFail("connection lost");
      break;
  }
}

// --- Map decoding (worker) ------------------------------------------------------------------------

void mapPump() {
  if (s_swapPending.load()) return;  // the UI has not taken the last one yet
  if (s_restartPending.load()) return;  // no point: the firmware restarts in a moment
  // While an update is written the glass shows its progress, not the map: a decode (1.5–3 s of
  // this task) would only hold up the flash writes and their acknowledgements. The image waits.
  if (s_otaActive) return;
  MapJob job;
  bool have = false;
  portENTER_CRITICAL(&s_lock);
  if (s_jobPending) {
    job = s_job;
    s_jobPending = false;
    have = true;
  }
  portEXIT_CRITICAL(&s_lock);
  if (!have) return;
  const int back = 1 - s_front;  // stable: only the UI task swaps, and only while a swap is pending
  const int64_t t0 = esp_timer_get_time();
  const bool ok = ui::decodeMap(job.jpg, job.len, s_mapBuf[back], job.w, job.h, feedWatchdog);
  const int64_t us = esp_timer_get_time() - t0;
  heap_caps_free(job.jpg);
  if (!ok) {
    Serial.printf("map: #%u did not decode\n", job.id);
    queueState("map", "error", job.id, "decode");
    return;
  }
  s_backImg = MapImage{s_mapBuf[back], job.w, job.h, job.lat, job.lon, job.mpp, job.id,
                       ui::mapEdgeColour(s_mapBuf[back], job.w, job.h)};
  memcpy(s_backImg.attr, job.attr, sizeof(s_backImg.attr));
  s_swapPending.store(true);
  Serial.printf("map: #%u decoded (%dx%d, %u kB JPEG) in %d ms\n", job.id, job.w, job.h,
                static_cast<unsigned>(job.len / 1024), static_cast<int>(us / 1000));
}

// --- Picture (worker) -------------------------------------------------------------------------------

bool writeWallpaper(const uint8_t* jpg, size_t len) {
  if (s_wallPart == nullptr || len + kWallHeader > s_wallPart->size) return false;
  const size_t total = (len + kWallHeader + kSector - 1) / kSector * kSector;
  for (size_t off = 0; off < total; off += kSector) {
    if (esp_partition_erase_range(s_wallPart, off, kSector) != ESP_OK) return false;
    feedWatchdog();
  }
  for (size_t off = 0; off < len; off += kSector) {
    const size_t n = len - off < kSector ? len - off : kSector;
    if (esp_partition_write(s_wallPart, kWallHeader + off, jpg + off, n) != ESP_OK) return false;
    feedWatchdog();
  }
  const uint32_t header[4] = {kWallMagic, static_cast<uint32_t>(len), 0, 0};
  return esp_partition_write(s_wallPart, 0, header, sizeof(header)) == ESP_OK;
}

void imgPump() {
  if (s_wallSwap.load() || s_restartPending.load() || s_otaActive) return;
  if (s_imgClear.exchange(false)) {
    if (s_wallPart != nullptr) esp_partition_erase_range(s_wallPart, 0, kSector);
    s_wallStored.store(false);
    s_wallDrop.store(true);
    queueState("img", "cleared", 0);
    Serial.println("img: cleared");
  }
  uint8_t* jpg = nullptr;
  size_t len = 0;
  uint8_t id = 0;
  portENTER_CRITICAL(&s_lock);
  if (s_imgJob != nullptr) {
    jpg = s_imgJob;
    len = s_imgJobLen;
    id = s_imgJobId;
    s_imgJob = nullptr;
  }
  portEXIT_CRITICAL(&s_lock);
  if (jpg == nullptr) return;
  const int back = 1 - s_wallFront;
  const int64_t t0 = esp_timer_get_time();
  const bool ok = s_wallBuf[back] != nullptr && ui::decodeWallpaper(jpg, len, s_wallBuf[back], feedWatchdog);
  if (!ok) {
    heap_caps_free(jpg);
    Serial.printf("img: #%u did not decode\n", id);
    queueState("img", "error", id, "decode");
    return;
  }
  const bool saved = writeWallpaper(jpg, len);
  heap_caps_free(jpg);
  if (saved) s_wallStored.store(true);
  s_wallSwap.store(true);
  Serial.printf("img: #%u decoded and %s (%u kB) in %d ms\n", id, saved ? "saved" : "NOT saved",
                static_cast<unsigned>(len / 1024), static_cast<int>((esp_timer_get_time() - t0) / 1000));
  queueState("img", saved ? "ready" : "error", id, saved ? nullptr : "flash");
}

/** At boot: the stored picture into the front buffer. */
void loadWallpaper() {
  s_wallPart = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, nullptr);
  if (s_wallPart == nullptr || s_wallBuf[0] == nullptr) return;
  uint32_t header[4] = {0};
  if (esp_partition_read(s_wallPart, 0, header, sizeof(header)) != ESP_OK || header[0] != kWallMagic ||
      header[1] == 0 || header[1] > kWallJpgMax) {
    return;
  }
  uint8_t* jpg = static_cast<uint8_t*>(heap_caps_malloc(header[1], MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (jpg == nullptr) return;
  const bool ok = esp_partition_read(s_wallPart, kWallHeader, jpg, header[1]) == ESP_OK &&
                  ui::decodeWallpaper(jpg, header[1], s_wallBuf[0]);
  heap_caps_free(jpg);
  if (!ok) {
    Serial.println("img: the stored picture did not decode");
    return;
  }
  s_wallFront = 0;
  s_wallImg.px = s_wallBuf[0];
  s_haveWall = true;
  s_wallStored.store(true);
  Serial.printf("img: stored picture loaded (%u kB)\n", static_cast<unsigned>(header[1] / 1024));
}

// --- Icons (worker) ------------------------------------------------------------------------------

bool writeIcon(int slot, const char* app, const uint8_t* jpg, size_t len) {
  if (s_wallPart == nullptr || len > kIconJpgMax) return false;
  const size_t base = kIconBase + static_cast<size_t>(slot) * kIconStride;
  if (base + kIconStride > s_wallPart->size) return false;
  const size_t total = 4096 + (len + kSector - 1) / kSector * kSector;
  for (size_t off = 0; off < total; off += kSector) {
    if (esp_partition_erase_range(s_wallPart, base + off, kSector) != ESP_OK) return false;
    feedWatchdog();
  }
  if (esp_partition_write(s_wallPart, base + 4096, jpg, len) != ESP_OK) return false;
  uint32_t header[4 + 16] = {kIconMagic, static_cast<uint32_t>(len), 0, 0};
  snprintf(reinterpret_cast<char*>(&header[4]), 64, "%s", app);
  return esp_partition_write(s_wallPart, base, header, sizeof(header)) == ESP_OK;
}

/** At boot: the icons kept in flash into the cache, each in the slot it was saved from. */
void loadIcons() {
  if (s_wallPart == nullptr || s_iconTmp == nullptr) return;
  uint8_t* jpg = static_cast<uint8_t*>(heap_caps_malloc(kIconJpgMax, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (jpg == nullptr) return;
  int loaded = 0;
  for (int i = 0; i < kIcons; i++) {
    const size_t base = kIconBase + static_cast<size_t>(i) * kIconStride;
    uint32_t header[4 + 16] = {0};
    if (s_icons[i].px == nullptr || base + kIconStride > s_wallPart->size ||
        esp_partition_read(s_wallPart, base, header, sizeof(header)) != ESP_OK || header[0] != kIconMagic ||
        header[1] == 0 || header[1] > kIconJpgMax) {
      continue;
    }
    char app[64];
    memcpy(app, &header[4], sizeof(app));
    app[sizeof(app) - 1] = 0;
    if (app[0] == 0 || esp_partition_read(s_wallPart, base + 4096, jpg, header[1]) != ESP_OK ||
        !ui::decodeImage(jpg, header[1], s_icons[i].px, AppIcon::kSize, AppIcon::kSize)) {
      continue;
    }
    memcpy(s_icons[i].app, app, sizeof(app));
    s_icons[i].ready = true;
    loaded++;
  }
  heap_caps_free(jpg);
  if (loaded > 0) Serial.printf("icon: %d kept icons loaded\n", loaded);
}

void iconPump() {
  uint8_t* jpg = nullptr;
  size_t len = 0;
  uint8_t id = 0;
  char app[64];
  portENTER_CRITICAL(&s_lock);
  if (s_iconJob != nullptr) {
    jpg = s_iconJob;
    len = s_iconJobLen;
    id = s_iconJobId;
    memcpy(app, s_iconJobApp, sizeof(app));
    s_iconJob = nullptr;
  }
  portEXIT_CRITICAL(&s_lock);
  if (jpg == nullptr) return;
  const bool ok = s_iconTmp != nullptr &&
                  ui::decodeImage(jpg, len, s_iconTmp, AppIcon::kSize, AppIcon::kSize, feedWatchdog);
  if (!ok) {
    heap_caps_free(jpg);
    Serial.printf("icon: #%u for %s did not decode\n", id, app);
    queueState("icon", "error", id, "decode");
    return;
  }
  // The same app's slot, a free one, or the one shown least recently - never the one on the glass.
  int slot = -1;
  portENTER_CRITICAL(&s_lock);
  for (int i = 0; i < kIcons && slot < 0; i++) {
    if (s_icons[i].px != nullptr && strcmp(s_icons[i].app, app) == 0 && i != s_iconShown) slot = i;
  }
  for (int i = 0; i < kIcons && slot < 0; i++) {
    if (s_icons[i].px != nullptr && s_icons[i].app[0] == 0) slot = i;
  }
  if (slot < 0) {
    for (int i = 0; i < kIcons; i++) {
      if (s_icons[i].px == nullptr || i == s_iconShown) continue;
      if (slot < 0 || s_icons[i].used < s_icons[slot].used) slot = i;
    }
  }
  if (slot >= 0) {
    s_icons[slot].ready = false;
    memcpy(s_icons[slot].app, app, sizeof(s_icons[slot].app));
  }
  portEXIT_CRITICAL(&s_lock);
  if (slot < 0) {
    heap_caps_free(jpg);
    queueState("icon", "error", id, "no memory");
    return;
  }
  memcpy(s_icons[slot].px, s_iconTmp, kIconPx * 2);
  portENTER_CRITICAL(&s_lock);
  s_icons[slot].ready = true;
  s_icons[slot].used = ++s_iconClock;
  portEXIT_CRITICAL(&s_lock);
  const bool saved = writeIcon(slot, app, jpg, len);
  heap_caps_free(jpg);
  Serial.printf("icon: %s (%u bytes)%s\n", app, static_cast<unsigned>(len), saved ? "" : " - NOT saved");
  queueState("icon", "ready", id);
}

void workerTask(void*) {
  // Watched: a worker stuck for 5 s (flash, decoding) resets the display - on probation that is a
  // rollback. The decode feeds the watchdog as it goes.
  esp_task_wdt_add(nullptr);
  for (;;) {
    esp_task_wdt_reset();
    Cmd c;
    while (xQueueReceive(s_cmds, &c, 0) == pdTRUE) handleCmd(c);
    otaPump();
    Out o;
    while (xQueueReceive(s_out, &o, 0) == pdTRUE) ble::send(o.json, o.len);
    mapPump();
    imgPump();
    iconPump();
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
  }
}

void postCmd(const Cmd& c) {
  if (xQueueSend(s_cmds, &c, 0) != pdTRUE) Serial.println("transfers: command queue full");
  if (s_worker) xTaskNotifyGive(s_worker);
}

// --- NimBLE task: receiving ---------------------------------------------------------------------

void mapControl(const Message& m) {
  if (m.op != TransferOp::Begin) return;
  rxstats::mapBegin++;
  if (m.w <= 0 || m.h <= 0 || m.w > kMapMaxSide || m.h > kMapMaxSide || m.size == 0 || m.size > kMapJpgMax ||
      m.mpp <= 0 || !m.hasPos) {
    rxstats::mapRejected++;
    queueState("map", "error", m.id, "unsupported");
    return;
  }
  uint8_t* buf = static_cast<uint8_t*>(heap_caps_malloc(m.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (buf == nullptr) {
    queueState("map", "error", m.id, "no memory");
    return;
  }
  uint8_t* old = s_mapRx.jpg;
  s_mapRx = MapJob{buf, m.size, m.w, m.h, m.lat, m.lon, m.mpp, static_cast<uint8_t>(m.id)};
  memcpy(s_mapRx.attr, m.attr, sizeof(s_mapRx.attr));
  s_mapSlot.begin(static_cast<uint8_t>(m.id), m.size);
  if (old) heap_caps_free(old);
}

void imgControl(const Message& m) {
  if (m.op == TransferOp::Clear) {
    s_imgSlot.close();
    s_imgClear.store(true);
    if (s_worker) xTaskNotifyGive(s_worker);
    return;
  }
  if (m.op != TransferOp::Begin) return;
  if (m.w != Wallpaper::kSize || m.h != Wallpaper::kSize || m.size == 0 || m.size > kWallJpgMax ||
      s_wallBuf[0] == nullptr || s_wallBuf[1] == nullptr) {
    queueState("img", "error", m.id, "unsupported");
    return;
  }
  uint8_t* buf = static_cast<uint8_t*>(heap_caps_malloc(m.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (buf == nullptr) {
    queueState("img", "error", m.id, "no memory");
    return;
  }
  uint8_t* old = s_imgRx;
  s_imgRx = buf;
  s_imgSlot.begin(static_cast<uint8_t>(m.id), m.size);
  if (old) heap_caps_free(old);
}

void iconControl(const Message& m) {
  if (m.op != TransferOp::Begin) return;
  if (m.w != AppIcon::kSize || m.h != AppIcon::kSize || m.size == 0 || m.size > kIconJpgMax || m.app[0] == 0 ||
      s_iconTmp == nullptr) {
    queueState("icon", "error", m.id, "unsupported");
    return;
  }
  uint8_t* buf = static_cast<uint8_t*>(heap_caps_malloc(m.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (buf == nullptr) {
    queueState("icon", "error", m.id, "no memory");
    return;
  }
  uint8_t* old = s_iconRx;
  s_iconRx = buf;
  snprintf(s_iconRxApp, sizeof(s_iconRxApp), "%s", m.app);
  s_iconSlot.begin(static_cast<uint8_t>(m.id), m.size);
  if (old) heap_caps_free(old);
}

void routeControl(const Message& m) {
  if (m.op == TransferOp::Clear) {
    portENTER_CRITICAL(&s_lock);
    s_routeClear = true;
    portEXIT_CRITICAL(&s_lock);
    s_routeSlot.close();
    return;
  }
  if (m.op != TransferOp::Begin) return;
  rxstats::routeBegin++;
  if (m.size == 0 || m.size > kRouteMax || (m.size % 4) != 0 || !m.hasPos) return;
  uint8_t* buf = static_cast<uint8_t*>(heap_caps_malloc(m.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (buf == nullptr) return;
  uint8_t* old = s_routeRx;
  s_routeRx = buf;
  s_routeRxLat = m.lat;
  s_routeRxLon = m.lon;
  s_routeSlot.begin(static_cast<uint8_t>(m.id), m.size);
  if (old) heap_caps_free(old);
}

void otaControl(const Message& m) {
  Cmd c{};
  c.id = static_cast<uint8_t>(m.id);
  c.size = m.size;
  snprintf(c.sha, sizeof(c.sha), "%s", m.sha256);
  snprintf(c.version, sizeof(c.version), "%s", m.version);
  switch (m.op) {
    case TransferOp::Begin:
      c.kind = Cmd::OtaBegin;
      // No more bytes into the ring for the old transfer: this task is the ring's only producer,
      // so once the slot is closed here the worker can reset the ring and open the new one.
      closeOtaSlot();
      break;
    case TransferOp::End:
      c.kind = Cmd::OtaEnd;
      break;
    case TransferOp::Abort:
      c.kind = Cmd::OtaAbort;
      break;
    default:
      return;
  }
  postCmd(c);
}

enum class Into : uint8_t { Map, Route, Image, Icon };

/** Map / route / picture bytes: straight into their PSRAM buffer. */
void takeInto(bulk::Slot& slot, uint8_t* dst, const bulk::Chunk& ch, Into kind) {
  const uint32_t at = slot.next();
  const bulk::Slot::Verdict v = slot.offer(ch.offset, ch.len);
  if (v == bulk::Slot::Verdict::AskFrom) {
    sendFromNow(slot.id(), slot.next());
    return;
  }
  if (v != bulk::Slot::Verdict::Take) return;
  memcpy(dst + at, ch.data, ch.len);
  uint32_t ack = 0;
  if (slot.stored(slot.next(), ack)) sendGotNow(slot.id(), ack);
  if (!slot.received()) return;
  slot.close();
  if (kind == Into::Icon) {
    uint8_t* dropped = nullptr;
    portENTER_CRITICAL(&s_lock);
    dropped = s_iconJob;  // one waiting at a time: the newer one wins (the app asks again)
    s_iconJob = s_iconRx;
    s_iconJobLen = slot.size();
    s_iconJobId = slot.id();
    memcpy(s_iconJobApp, s_iconRxApp, sizeof(s_iconJobApp));
    portEXIT_CRITICAL(&s_lock);
    s_iconRx = nullptr;
    if (dropped) heap_caps_free(dropped);
    if (s_worker) xTaskNotifyGive(s_worker);
  } else if (kind == Into::Image) {
    uint8_t* dropped = nullptr;
    portENTER_CRITICAL(&s_lock);
    dropped = s_imgJob;  // a newer picture replaces one not decoded yet
    s_imgJob = s_imgRx;
    s_imgJobLen = slot.size();
    s_imgJobId = slot.id();
    portEXIT_CRITICAL(&s_lock);
    s_imgRx = nullptr;
    if (dropped) heap_caps_free(dropped);
    if (s_worker) xTaskNotifyGive(s_worker);
  } else if (kind == Into::Map) {
    MapJob dropped;
    portENTER_CRITICAL(&s_lock);
    if (s_jobPending) dropped = s_job;  // a newer image replaces one not decoded yet
    s_job = s_mapRx;
    s_jobPending = true;
    portEXIT_CRITICAL(&s_lock);
    s_mapRx = MapJob{};
    if (dropped.jpg) heap_caps_free(dropped.jpg);
    if (s_worker) xTaskNotifyGive(s_worker);
  } else {
    int16_t* dropped = nullptr;
    portENTER_CRITICAL(&s_lock);
    dropped = s_routeNew;
    s_routeNew = reinterpret_cast<int16_t*>(s_routeRx);
    s_routeNewLine = RouteLine{s_routeNew, static_cast<int>(slot.size() / 4), s_routeRxLat, s_routeRxLon};
    s_routeClear = false;
    portEXIT_CRITICAL(&s_lock);
    s_routeRx = nullptr;
    if (dropped) heap_caps_free(dropped);
  }
}

}  // namespace

bool begin() {
  esp_timer_create_args_t restart{};
  restart.callback = restartNow;
  restart.name = "ota-restart";
  if (esp_timer_create(&restart, &s_restartTimer) != ESP_OK) s_restartTimer = nullptr;
  s_out = xQueueCreate(16, sizeof(Out));
  s_cmds = xQueueCreate(4, sizeof(Cmd));
  s_ring = static_cast<uint8_t*>(heap_caps_malloc(kRingSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  const size_t bytes = static_cast<size_t>(mapPixels(kMapMaxSide, kMapMaxSide)) * 2;
  for (auto& b : s_mapBuf) {
    b = static_cast<uint16_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (b == nullptr) {
      Serial.println("transfers: no PSRAM for the map buffers - no map");
    }
  }
  const size_t wallBytes = static_cast<size_t>(Wallpaper::kSize) * Wallpaper::kSize * 2;
  for (auto& b : s_wallBuf) b = static_cast<uint16_t*>(heap_caps_malloc(wallBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  loadWallpaper();
  s_iconTmp = static_cast<uint16_t*>(heap_caps_malloc(kIconPx * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  for (IconSlot& slot : s_icons) {
    slot = IconSlot{};
    slot.px = static_cast<uint16_t*>(heap_caps_malloc(kIconPx * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  loadIcons();
  // Core 0 next to BLE, the push and the second drawing task (same priority: it takes turns
  // with the drawing instead of waiting for a gap that never comes in a busy layout).
  xTaskCreatePinnedToCore(workerTask, "bulk", 8192, nullptr, 2, &s_worker, 0);
  return s_mapBuf[0] != nullptr && s_mapBuf[1] != nullptr;
}

void setAuthorized(bool authorized) { s_authorized.store(authorized); }

void control(const Message& m) {
  if (!s_authorized.load()) return;  // only after welcome
  switch (m.type) {
    case MsgType::Ota:
      otaControl(m);
      break;
    case MsgType::Map:
      if (s_mapBuf[0] && s_mapBuf[1]) mapControl(m);
      break;
    case MsgType::Route:
      routeControl(m);
      break;
    case MsgType::Image:
      imgControl(m);
      break;
    case MsgType::Icon:
      iconControl(m);
      break;
    default:
      break;
  }
}

void onBulk(const uint8_t* data, size_t len) {
  rxstats::bulkBytes += len;
  if (!s_authorized.load()) return;
  bulk::Chunk ch;
  if (!bulk::parseChunk(data, len, ch)) return;

  if (s_mapSlot.active() && ch.id == s_mapSlot.id()) {
    takeInto(s_mapSlot, s_mapRx.jpg, ch, Into::Map);
    return;
  }
  if (s_routeSlot.active() && ch.id == s_routeSlot.id()) {
    takeInto(s_routeSlot, s_routeRx, ch, Into::Route);
    return;
  }
  if (s_imgSlot.active() && ch.id == s_imgSlot.id()) {
    takeInto(s_imgSlot, s_imgRx, ch, Into::Image);
    return;
  }
  if (s_iconSlot.active() && ch.id == s_iconSlot.id()) {
    takeInto(s_iconSlot, s_iconRx, ch, Into::Icon);
    return;
  }

  // Firmware: into the ring for the worker, if there is room (there always is when the phone
  // keeps to its window; otherwise drop - it resends after 3 s without an acknowledgement).
  portENTER_CRITICAL(&s_lock);
  const bool mine = s_otaSlot.active() && ch.id == s_otaSlot.id();
  portEXIT_CRITICAL(&s_lock);
  if (!mine || s_ring == nullptr) return;
  const uint32_t head = s_ringHead.load(std::memory_order_relaxed);
  const uint32_t tail = s_ringTail.load(std::memory_order_acquire);
  if (ch.len > kRingSize - (head - tail)) return;
  portENTER_CRITICAL(&s_lock);
  const uint32_t next = s_otaSlot.next();
  const bulk::Slot::Verdict v = s_otaSlot.offer(ch.offset, ch.len);
  portEXIT_CRITICAL(&s_lock);
  if (v == bulk::Slot::Verdict::AskFrom) {
    sendFromNow(ch.id, next);
    return;
  }
  if (v != bulk::Slot::Verdict::Take) return;
  const size_t at = head % kRingSize;
  const size_t first = ch.len < kRingSize - at ? ch.len : kRingSize - at;
  memcpy(s_ring + at, ch.data, first);
  if (ch.len > first) memcpy(s_ring, ch.data + first, ch.len - first);
  s_ringHead.store(head + static_cast<uint32_t>(ch.len), std::memory_order_release);
  if (s_worker) xTaskNotifyGive(s_worker);
}

void onDisconnect() {
  s_authorized.store(false);
  s_mapSlot.close();
  s_routeSlot.close();
  s_imgSlot.close();
  s_iconSlot.close();
  Cmd c{};
  c.kind = Cmd::Disconnected;
  postCmd(c);
}

void frameBegin(uint64_t nowMs) {
  if (s_wallDrop.exchange(false)) s_haveWall = false;
  if (s_wallSwap.load()) {
    s_wallFront = 1 - s_wallFront;
    s_wallImg.px = s_wallBuf[s_wallFront];
    s_haveWall = true;
    s_wallSwap.store(false);
    if (s_worker) xTaskNotifyGive(s_worker);
  }
  if (s_swapPending.load()) {
    s_front = 1 - s_front;
    s_frontImg = s_backImg;
    s_haveFront = true;
    s_swapPending.store(false);
    char buf[64];
    queueOut(buf, proto::buildTransferState(buf, sizeof(buf), "map", "ready", s_frontImg.id));
    if (s_worker) xTaskNotifyGive(s_worker);  // the next image may be waiting for the spare buffer
  }

  int16_t* oldRoute = nullptr;
  portENTER_CRITICAL(&s_lock);
  if (s_routeClear) {
    oldRoute = s_routeCur;
    s_routeCur = nullptr;
    s_haveRoute = false;
    s_routeClear = false;
  } else if (s_routeNew != nullptr) {
    oldRoute = s_routeCur;
    s_routeCur = s_routeNew;
    s_routeLine = s_routeNewLine;
    s_routeNew = nullptr;
    s_haveRoute = true;
  }
  if (s_update.phase == Phase::Failed && millis() - s_failedAt > kFailedShowMs) s_update.phase = Phase::None;
  portEXIT_CRITICAL(&s_lock);
  if (oldRoute) heap_caps_free(oldRoute);
  (void)nowMs;
}

const MapImage* map() { return s_haveFront ? &s_frontImg : nullptr; }

const RouteLine* route() { return s_haveRoute ? &s_routeLine : nullptr; }

const Wallpaper* wallpaper() { return s_haveWall ? &s_wallImg : nullptr; }

bool hasWallpaper() { return s_wallStored.load(); }

const AppIcon* icon(const char* app) {
  if (app == nullptr || app[0] == 0) return nullptr;
  const uint16_t* px = nullptr;
  portENTER_CRITICAL(&s_lock);
  for (int i = 0; i < kIcons; i++) {
    if (s_icons[i].ready && strcmp(s_icons[i].app, app) == 0) {
      px = s_icons[i].px;
      s_iconShown = i;
      s_icons[i].used = ++s_iconClock;
      break;
    }
  }
  portEXIT_CRITICAL(&s_lock);
  if (px == nullptr) return nullptr;
  s_iconView.px = px;
  return &s_iconView;
}

bool hasIcon(const char* app) {
  if (app == nullptr || app[0] == 0) return false;
  bool found = false;
  portENTER_CRITICAL(&s_lock);
  for (int i = 0; i < kIcons && !found; i++) found = s_icons[i].ready && strcmp(s_icons[i].app, app) == 0;
  portEXIT_CRITICAL(&s_lock);
  return found;
}

Frame::Update update() {
  portENTER_CRITICAL(&s_lock);
  Frame::Update u = s_update;
  portEXIT_CRITICAL(&s_lock);
  return u;
}

bool loadLocalMap(const uint8_t* jpg, size_t len, int w, int h, double lat, double lon, float mpp) {
  if (!s_mapBuf[0] || !s_mapBuf[1] || w > kMapMaxSide || h > kMapMaxSide) return false;
  uint8_t* copy = static_cast<uint8_t*>(heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (copy == nullptr) return false;
  memcpy(copy, jpg, len);
  MapJob dropped;
  portENTER_CRITICAL(&s_lock);
  if (s_jobPending) dropped = s_job;
  s_job = MapJob{copy, len, w, h, lat, lon, mpp, 0};
  s_jobPending = true;
  portEXIT_CRITICAL(&s_lock);
  if (dropped.jpg) heap_caps_free(dropped.jpg);
  if (s_worker) xTaskNotifyGive(s_worker);
  return true;
}

}  // namespace monav::device::transfers
