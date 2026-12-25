#include "core/protocol.h"

#include <ArduinoJson.h>
#include <algorithm>

#include <cmath>
#include <cstdio>
#include <cstring>

namespace monav::proto {

// --- Framing ---------------------------------------------------------------------------------

void Reassembler::reset() {
  len_ = 0;
  active_ = false;
  nextSeq_ = 0;
  buf_[0] = 0;
}

bool Reassembler::feed(const uint8_t* data, size_t len) {
  if (data == nullptr || len == 0) return false;
  const uint8_t hdr = data[0];
  const uint8_t seq = hdr & kSeqMask;
  const uint8_t* payload = data + 1;
  const size_t n = len - 1;

  if (hdr & kFirst) {
    if (active_) dropped_++;  // a new message started before the last one ended
    active_ = true;
    len_ = 0;
  } else if (!active_) {
    return false;  // continuation without a start: nothing to attach it to
  } else if (seq != nextSeq_) {
    active_ = false;  // gap: what was collected is incomplete
    len_ = 0;
    dropped_++;
    return false;
  }

  if (len_ + n > kMaxMessage) {
    active_ = false;
    len_ = 0;
    dropped_++;
    return false;
  }
  memcpy(buf_ + len_, payload, n);
  len_ += n;
  nextSeq_ = (seq + 1) & kSeqMask;

  if (hdr & kLast) {
    active_ = false;
    buf_[len_] = 0;
    return true;
  }
  return false;
}

// --- Parsing ---------------------------------------------------------------------------------

namespace {

void copyStr(char* dst, size_t cap, const char* src) {
  if (cap == 0) return;
  if (src == nullptr) {
    dst[0] = 0;
    return;
  }
  size_t i = 0;
  for (; i + 1 < cap && src[i]; i++) dst[i] = src[i];
  // Cut short: do not leave half a UTF-8 sequence at the end.
  if (src[i] != 0) {
    while (i > 0 && (static_cast<uint8_t>(src[i]) & 0xC0) == 0x80) i--;
  }
  dst[i] = 0;
}

bool eq(const char* a, const char* b) { return a != nullptr && strcmp(a, b) == 0; }

int64_t asTime(JsonVariantConst v) {
  if (v.is<int64_t>()) return v.as<int64_t>();
  if (v.is<double>()) return static_cast<int64_t>(std::llround(v.as<double>()));
  return 0;
}

float asFloat(JsonVariantConst v, float fallback = 0) {
  if (v.is<float>() || v.is<int>() || v.is<double>()) return v.as<float>();
  return fallback;
}

/** An int, clamped to int's range: a 64-bit value or a huge double never wraps around. */
int asInt(JsonVariantConst v, int fallback) {
  constexpr double lo = static_cast<double>(INT32_MIN), hi = static_cast<double>(INT32_MAX);
  if (v.is<int>()) return v.as<int>();
  if (v.is<int64_t>()) {
    const int64_t n = v.as<int64_t>();
    return n > INT32_MAX ? INT32_MAX : n < INT32_MIN ? INT32_MIN : static_cast<int>(n);
  }
  if (v.is<float>() || v.is<double>()) {
    const double d = v.as<double>();
    if (std::isnan(d)) return fallback;
    return d >= hi ? INT32_MAX : d <= lo ? INT32_MIN : static_cast<int>(std::lround(d));
  }
  return fallback;
}

/** A sign's limit in km/h: 0 (none) unless it is a real one. */
int asVmax(JsonVariantConst v) {
  const int n = asInt(v, 0);
  return n > 0 && n <= kMaxLimit ? n : 0;
}

LightState lightState(const char* s) {
  if (eq(s, "red")) return LightState::Red;
  if (eq(s, "green")) return LightState::Green;
  if (eq(s, "uncertain")) return LightState::Uncertain;
  return LightState::Unknown;
}

Lane lane(const char* s) {
  if (eq(s, "left")) return Lane::Left;
  if (eq(s, "right")) return Lane::Right;
  if (eq(s, "straight")) return Lane::Straight;
  return Lane::All;
}

CamKind camKind(const char* s) {
  if (eq(s, "fixed")) return CamKind::Fixed;
  if (eq(s, "mobile")) return CamKind::Mobile;
  if (eq(s, "redlight")) return CamKind::RedLight;
  if (eq(s, "section")) return CamKind::Section;
  if (eq(s, "distance")) return CamKind::Distance;
  return CamKind::Other;
}

TurnKind turnKind(const char* s) {
  static const struct {
    const char* name;
    TurnKind kind;
  } kTable[] = {
      {"straight", TurnKind::Straight},       {"slightLeft", TurnKind::SlightLeft},
      {"left", TurnKind::Left},               {"sharpLeft", TurnKind::SharpLeft},
      {"slightRight", TurnKind::SlightRight}, {"right", TurnKind::Right},
      {"sharpRight", TurnKind::SharpRight},   {"uTurn", TurnKind::UTurn},
      {"keepLeft", TurnKind::KeepLeft},       {"keepRight", TurnKind::KeepRight},
      {"roundabout", TurnKind::Roundabout},   {"arrive", TurnKind::Arrive},
  };
  for (const auto& e : kTable) {
    if (eq(s, e.name)) return e.kind;
  }
  return TurnKind::Other;
}

void parseScene(JsonObjectConst doc, Scene& sc) {
  sc.at = asTime(doc["at"]);

  JsonObjectConst light = doc["light"];
  if (!light.isNull()) {
    sc.light.present = true;
    sc.light.st = lightState(light["st"]);
    sc.light.from = asTime(light["from"]);
    sc.light.to = asTime(light["to"]);
    sc.light.d = asFloat(light["d"]);
    sc.light.adv = asInt(light["adv"], -1);
    sc.light.lane = lane(light["turn"]);
  }

  JsonObjectConst cam = doc["cam"];
  if (!cam.isNull()) {
    sc.cam.present = true;
    sc.cam.kind = camKind(cam["k"]);
    sc.cam.d = asFloat(cam["d"]);
    sc.cam.vmax = asVmax(cam["vmax"]);
    copyStr(sc.cam.label, sizeof(sc.cam.label), cam["label"]);
  }

  JsonObjectConst sec = doc["sec"];
  if (!sec.isNull()) {
    sc.sec.present = true;
    sc.sec.vmax = asVmax(sec["vmax"]);
    sc.sec.avg = asFloat(sec["avg"]);
  }

  JsonObjectConst turn = doc["turn"];
  if (!turn.isNull()) {
    sc.turn.present = true;
    sc.turn.kind = turnKind(turn["k"]);
    sc.turn.d = asFloat(turn["d"]);
    copyStr(sc.turn.road, sizeof(sc.turn.road), turn["road"]);
    sc.turn.exit = asInt(turn["exit"], 0);
    sc.turn.eta = asTime(turn["eta"]);
  }
}

/**
 * A name cut off by copyStr may end in half a UTF-8 character: drop it, the fonts would draw a
 * box.
 */
void trimUtf8(char* s) {
  size_t n = strlen(s);
  if (n == 0) return;
  size_t start = n - 1;
  while (start > 0 && (static_cast<uint8_t>(s[start]) & 0xC0) == 0x80) start--;
  const uint8_t lead = static_cast<uint8_t>(s[start]);
  const size_t need = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4;
  if (n - start < need) s[start] = 0;
}

void parsePlace(JsonObjectConst obj, Message& out) {
  JsonVariantConst lat = obj["lat"], lon = obj["lon"];
  if ((lat.is<double>() || lat.is<int>()) && (lon.is<double>() || lon.is<int>())) {
    out.lat = lat.as<double>();
    out.lon = lon.as<double>();
    out.hasPos = std::isfinite(out.lat) && std::isfinite(out.lon) && std::fabs(out.lat) <= 90.0 &&
                 std::fabs(out.lon) <= 180.0;
  }
}

}  // namespace

Layout layoutFromName(const char* s) {
  if (eq(s, "map")) return Layout::Map;
  if (eq(s, "focus")) return Layout::Focus;
  if (eq(s, "clock")) return Layout::Clock;
  if (eq(s, "light")) return Layout::Light;
  return Layout::Hud;
}

Theme themeFromName(const char* s) {
  if (eq(s, "aurora")) return Theme::Aurora;
  if (eq(s, "orbit")) return Theme::Orbit;
  if (eq(s, "retro")) return Theme::Retro;
  if (eq(s, "photo")) return Theme::Photo;
  if (eq(s, "chrono")) return Theme::Chrono;
  if (eq(s, "stopwatch")) return Theme::Stopwatch;
  return Theme::Classic;
}

const char* themeName(Theme theme) {
  switch (theme) {
    case Theme::Aurora:
      return "aurora";
    case Theme::Orbit:
      return "orbit";
    case Theme::Retro:
      return "retro";
    case Theme::Photo:
      return "photo";
    case Theme::Chrono:
      return "chrono";
    case Theme::Stopwatch:
      return "stopwatch";
    default:
      return "classic";
  }
}

bool parse(const char* json, size_t len, Message& out) {
  out = Message{};
  JsonDocument doc;
  if (deserializeJson(doc, json, len) != DeserializationError::Ok) return false;
  JsonObjectConst obj = doc.as<JsonObjectConst>();
  if (obj.isNull()) return false;

  const char* t = obj["t"];
  if (!obj["now"].isNull()) {
    out.hasNow = true;
    out.now = asTime(obj["now"]);
  }
  if (obj["tz"].is<int>()) {
    out.hasTz = true;
    out.tzMin = obj["tz"].as<int>();
  }
  // hello, cfg (0.2.6): the language of the display's own texts
  if (const char* lang = obj["lang"]) {
    out.hasLang = true;
    out.lang = (strncmp(lang, "en", 2) == 0) ? Lang::En : Lang::De;
  }

  if (eq(t, "hello")) {
    out.type = MsgType::Hello;
    out.proto = asInt(obj["proto"], 0);
    copyStr(out.token, sizeof(out.token), obj["token"]);
  } else if (eq(t, "v")) {
    out.type = MsgType::Vehicle;
    out.kmh = asFloat(obj["kmh"]);
    if (!std::isfinite(out.kmh) || out.kmh < 0) out.kmh = 0;
    out.lim = asInt(obj["lim"], 0);
    if (out.lim < 0 || out.lim > kMaxLimit) out.lim = kNoLimit;
    parsePlace(obj, out);
    if (!obj["hdg"].isNull()) {
      out.hdg = asFloat(obj["hdg"]);
      out.hasHdg = std::isfinite(out.hdg);
    }
    out.park = obj["p"].is<bool>() && obj["p"].as<bool>();
    const char* ap = obj["ap"];
    out.assist = eq(ap, "fsd") ? Assist::Fsd : eq(ap, "on") ? Assist::Autopilot : Assist::None;
  } else if (eq(t, "s")) {
    out.type = MsgType::Scene;
    parseScene(obj, out.scene);
  } else if (eq(t, "cfg")) {
    out.type = MsgType::Config;
    out.bright = asInt(obj["bright"], -1);
    if (obj["auto"].is<int>()) out.autoBright = std::max(5, std::min(100, obj["auto"].as<int>()));
    if (obj["tilt"].is<bool>()) {
      out.hasTilt = true;
      out.tilt = obj["tilt"].as<bool>();
    }
    if (!obj["rot"].isNull()) {
      out.rot = asInt(obj["rot"], 0) % 360;
      if (out.rot < 0) out.rot += 360;
    }
    if (const char* layout = obj["layout"]) {
      out.hasLayout = true;
      out.layout = layoutFromName(layout);
    }
    if (const char* theme = obj["theme"]) {
      out.hasTheme = true;
      out.theme = themeFromName(theme);
    }
    if (obj["intro"].is<bool>()) {
      out.hasIntro = true;
      out.intro = obj["intro"].as<bool>();
    }
    if (obj["launch"].is<bool>()) {
      out.hasLaunch = true;
      out.launch = obj["launch"].as<bool>();
    }
    if (obj["tol"].is<int>()) {
      out.hasTolerance = true;
      out.tolerance = std::max(0, std::min(50, obj["tol"].as<int>()));
    }
    if (const char* ntf = obj["ntf"]) {
      out.hasNotices = true;
      out.notices = eq(ntf, "all") ? NoticeMode::All : eq(ntf, "calls") ? NoticeMode::Calls : NoticeMode::Off;
    }
    if (obj["ntfFull"].is<bool>()) {
      out.hasNoticeFull = true;
      out.noticeFull = obj["ntfFull"].as<bool>();
    }
    if (obj["ntfText"].is<bool>()) {
      out.hasNoticeText = true;
      out.noticeText = obj["ntfText"].as<bool>();
    }
    if (obj["eggs"].is<bool>()) {
      out.hasEggs = true;
      out.eggs = obj["eggs"].as<bool>();
    }
    if (obj["name"].is<const char*>()) {
      out.hasName = true;
      copyStr(out.name, sizeof(out.name), obj["name"]);
      trimUtf8(out.name);
    }
  } else if (eq(t, "chg")) {
    out.type = MsgType::Chargers;
    for (JsonArrayConst st : obj["st"].as<JsonArrayConst>()) {
      if (out.chargers.count >= Chargers::kMax) break;
      if (st.size() < 3) continue;
      Charger c;
      c.lat = st[0].as<double>();
      c.lon = st[1].as<double>();
      if (!std::isfinite(c.lat) || !std::isfinite(c.lon) || std::fabs(c.lat) > 90.0 || std::fabs(c.lon) > 180.0) continue;
      const int free = asInt(st[2], 0);
      c.free = static_cast<int16_t>(free < 0 ? 0 : free > 999 ? 999 : free);
      if (st.size() >= 4) {
        const int total = asInt(st[3], -1);
        c.total = static_cast<int16_t>(total < c.free ? -1 : total > 999 ? 999 : total);
      }
      out.chargers.st[out.chargers.count++] = c;
    }
  } else if (eq(t, "bat")) {
    out.type = MsgType::Battery;
    out.batOn = obj["on"].is<bool>() ? obj["on"].as<bool>() : true;
    if (!obj["soc"].isNull()) out.soc = asFloat(obj["soc"]);
    if (!obj["kw"].isNull()) out.kw = asFloat(obj["kw"]);
    if (!obj["km"].isNull()) out.km = asFloat(obj["km"]);
    if (!std::isfinite(out.soc) || out.soc < 0) out.soc = -1;
    if (out.soc > 100) out.soc = 100;
    if (!std::isfinite(out.kw)) out.kw = -1;
    if (!std::isfinite(out.km)) out.km = -1;
  } else if (eq(t, "bye")) {
    out.type = MsgType::Bye;
  } else if (eq(t, "ota") || eq(t, "map") || eq(t, "route") || eq(t, "img") || eq(t, "icon")) {
    out.type = eq(t, "ota")    ? MsgType::Ota
               : eq(t, "map")  ? MsgType::Map
               : eq(t, "img")  ? MsgType::Image
               : eq(t, "icon") ? MsgType::Icon
                               : MsgType::Route;
    const char* op = obj["op"];
    out.op = eq(op, "begin")     ? TransferOp::Begin
             : eq(op, "end")     ? TransferOp::End
             : eq(op, "abort")   ? TransferOp::Abort
             : eq(op, "clear")   ? TransferOp::Clear
             : eq(op, "missing") ? TransferOp::Missing
                                 : TransferOp::None;
    copyStr(out.app, sizeof(out.app), obj["app"]);
    out.id = asInt(obj["id"], 0);
    const int64_t size = asTime(obj["size"]);
    out.size = size > 0 && size < 0x7FFFFFFF ? static_cast<uint32_t>(size) : 0;
    copyStr(out.sha256, sizeof(out.sha256), obj["sha256"]);
    copyStr(out.version, sizeof(out.version), obj["version"]);
    out.w = asInt(obj["w"], 0);
    out.h = asInt(obj["h"], 0);
    out.mpp = asFloat(obj["mpp"]);
    copyStr(out.attr, sizeof(out.attr), obj["attr"]);
    parsePlace(obj, out);
  } else if (eq(t, "dev")) {
    out.type = MsgType::Dev;
    const char* layout = obj["layout"];
    if (layout != nullptr) {
      out.hasLayout = true;
      out.layout = layoutFromName(layout);
    }
  } else {
    out.type = MsgType::Unknown;
  }
  return true;
}

// --- Building --------------------------------------------------------------------------------

namespace {
size_t clampLen(int n, size_t cap) { return n < 0 ? 0 : static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1; }
}  // namespace

const char* layoutName(Layout layout) {
  switch (layout) {
    case Layout::Focus:
      return "focus";
    case Layout::Map:
      return "map";
    case Layout::Clock:
      return "clock";
    case Layout::Light:
      return "light";
    default:
      return "hud";
  }
}

size_t buildWelcome(char* out, size_t cap, const char* fw, const char* id, bool fresh, int bright, Layout layout,
                    bool image) {
  const int n = snprintf(out, cap,
                         "{\"t\":\"welcome\",\"fw\":\"%s\",\"proto\":%d,\"id\":\"%s\",\"fresh\":%s,"
                         "\"bright\":%d,\"layout\":\"%s\",\"img\":%s}",
                         fw, kVersion, id, fresh ? "true" : "false", bright, layoutName(layout),
                         image ? "true" : "false");
  return clampLen(n, cap);
}

size_t buildDenied(char* out, size_t cap, const char* id) {
  const int n = snprintf(out, cap, "{\"t\":\"denied\",\"id\":\"%s\"}", id);
  return n < 0 ? 0 : static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

size_t buildStatus(char* out, size_t cap, int bright, const Layout* layout) {
  int n;
  if (bright >= 0 && layout != nullptr) {
    n = snprintf(out, cap, "{\"t\":\"status\",\"bright\":%d,\"layout\":\"%s\"}", bright, layoutName(*layout));
  } else if (layout != nullptr) {
    n = snprintf(out, cap, "{\"t\":\"status\",\"layout\":\"%s\"}", layoutName(*layout));
  } else {
    n = snprintf(out, cap, "{\"t\":\"status\",\"bright\":%d}", bright);
  }
  return clampLen(n, cap);
}

size_t buildBulkGot(char* out, size_t cap, int id, uint32_t got) {
  return clampLen(snprintf(out, cap, "{\"t\":\"bulk\",\"id\":%d,\"got\":%lu}", id, static_cast<unsigned long>(got)),
                  cap);
}

size_t buildBulkFrom(char* out, size_t cap, int id, uint32_t from) {
  return clampLen(
      snprintf(out, cap, "{\"t\":\"bulk\",\"id\":%d,\"from\":%lu}", id, static_cast<unsigned long>(from)), cap);
}

size_t buildTransferState(char* out, size_t cap, const char* kind, const char* state, int id, const char* err) {
  int n;
  if (err != nullptr) {
    n = snprintf(out, cap, "{\"t\":\"%s\",\"st\":\"%s\",\"id\":%d,\"err\":\"%s\"}", kind, state, id, err);
  } else {
    n = snprintf(out, cap, "{\"t\":\"%s\",\"st\":\"%s\",\"id\":%d}", kind, state, id);
  }
  return clampLen(n, cap);
}

size_t buildRun(char* out, size_t cap, uint32_t ms, bool best) {
  return clampLen(snprintf(out, cap, "{\"t\":\"run\",\"ms\":%lu,\"best\":%s}", static_cast<unsigned long>(ms),
                           best ? "true" : "false"),
                  cap);
}

namespace {
/** A bundle identifier as it may go into JSON unescaped (letters, digits, dot, dash, underscore). */
void plainId(const char* in, char* out, size_t cap) {
  size_t n = 0;
  for (; in != nullptr && *in != 0 && n + 1 < cap; in++) {
    const char c = *in;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
      out[n++] = c;
    }
  }
  out[n] = 0;
}
}  // namespace

size_t buildIconRequest(char* out, size_t cap, const char* app) {
  char id[64];
  plainId(app, id, sizeof(id));
  if (id[0] == 0) return 0;
  return clampLen(snprintf(out, cap, "{\"t\":\"icon?\",\"app\":\"%s\"}", id), cap);
}

size_t buildNoticeState(char* out, size_t cap, const char* state) {
  return clampLen(snprintf(out, cap, "{\"t\":\"ntf\",\"st\":\"%s\"}", state), cap);
}

size_t buildInfo(char* out, size_t cap, const char* fw, const char* id, bool paired) {
  const int n = snprintf(out, cap, "{\"fw\":\"%s\",\"proto\":%d,\"id\":\"%s\",\"paired\":%s}", fw,
                         kVersion, id, paired ? "true" : "false");
  return n < 0 ? 0 : static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

}  // namespace monav::proto
