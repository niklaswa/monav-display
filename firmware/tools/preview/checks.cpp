// Host checks of the protocol and the app logic (run by tools/preview/render.sh before the
// previews are drawn). Framing edge cases, parsing, pairing, time sync and the timeouts.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <cmath>

#include "core/app.h"
#include "core/bulk.h"
#include "core/mapdata.h"
#include "core/nav.h"
#include "core/protocol.h"
#include "core/timesync.h"
#include "ui/maprender.h"
#include "ui/rotate.h"

using namespace monav;

namespace {

int g_failed = 0;
int g_passed = 0;

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (cond) {                                                        \
      g_passed++;                                                      \
    } else {                                                           \
      g_failed++;                                                      \
      printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
    }                                                                  \
  } while (0)

std::vector<uint8_t> chunk(uint8_t hdr, const char* payload) {
  std::vector<uint8_t> v{hdr};
  v.insert(v.end(), payload, payload + strlen(payload));
  return v;
}

bool feed(proto::Reassembler& r, const std::vector<uint8_t>& c) { return r.feed(c.data(), c.size()); }

void framing() {
  using proto::kFirst;
  using proto::kLast;
  proto::Reassembler r;

  CHECK(feed(r, chunk(kFirst | kLast | 5, "{\"t\":\"bye\"}")));
  CHECK(std::string(r.message()) == "{\"t\":\"bye\"}");

  // Three chunks in order.
  CHECK(!feed(r, chunk(kFirst | 10, "{\"t\":")));
  CHECK(!feed(r, chunk(11, "\"v\",")));
  CHECK(feed(r, chunk(kLast | 12, "\"kmh\":5}")));
  CHECK(std::string(r.message()) == "{\"t\":\"v\",\"kmh\":5}");

  // A gap drops the message; the next FIRST starts clean.
  CHECK(!feed(r, chunk(kFirst | 20, "{\"t\":")));
  CHECK(!feed(r, chunk(kLast | 22, "\"bye\"}")));
  CHECK(feed(r, chunk(kFirst | kLast | 23, "{}")));
  CHECK(std::string(r.message()) == "{}");

  // A FIRST in the middle drops what was collected.
  CHECK(!feed(r, chunk(kFirst | 30, "{\"t\":\"lost")));
  CHECK(feed(r, chunk(kFirst | kLast | 31, "{\"t\":\"bye\"}")));
  CHECK(std::string(r.message()) == "{\"t\":\"bye\"}");

  // Continuation without a start is ignored.
  CHECK(!feed(r, chunk(kLast | 40, "x\"}")));

  // Sequence numbers wrap at 64.
  CHECK(!feed(r, chunk(kFirst | 62, "{\"a\"")));
  CHECK(!feed(r, chunk(63, ":")));
  CHECK(!feed(r, chunk(0, "1")));
  CHECK(feed(r, chunk(kLast | 1, "}")));
  CHECK(std::string(r.message()) == "{\"a\":1}");

  // More than 1024 bytes is dropped.
  std::string big(600, 'x');
  CHECK(!feed(r, chunk(kFirst | 0, big.c_str())));
  CHECK(!feed(r, chunk(kLast | 1, big.c_str())));

  // fragment() → Reassembler round trip at the smallest chunk size and an MTU-sized one.
  for (size_t size : {size_t{20}, size_t{182}}) {
    std::string msg = "{\"t\":\"s\",\"turn\":{\"k\":\"left\",\"road\":\"" + std::string(300, 'r') + "\"}}";
    uint8_t seq = 60;
    proto::Reassembler rr;
    int done = 0;
    size_t chunks = 0;
    bool sized = true;
    proto::fragment(msg.data(), msg.size(), size, seq, [&](const uint8_t* d, size_t n) {
      chunks++;
      sized = sized && n <= size;
      if (rr.feed(d, n)) done++;
    });
    CHECK(sized);
    CHECK(done == 1);
    CHECK(std::string(rr.message()) == msg);
    CHECK(chunks == (msg.size() + size - 2) / (size - 1));
  }
}

void parsing() {
  Message m;
  const char* hello = "{\"t\":\"hello\",\"proto\":1,\"token\":\"abc\",\"lang\":\"en\",\"now\":1761220000123,\"x\":1}";
  CHECK(proto::parse(hello, strlen(hello), m));
  CHECK(m.type == MsgType::Hello && m.proto == 1 && std::string(m.token) == "abc");
  CHECK(m.hasLang && m.lang == Lang::En && m.hasNow && m.now == 1761220000123LL);

  const char* v = "{\"t\":\"v\",\"now\":1761220000123,\"kmh\":87.4}";
  CHECK(proto::parse(v, strlen(v), m));
  CHECK(m.type == MsgType::Vehicle && m.lim == 0 && m.kmh > 87.3f && m.kmh < 87.5f);

  const char* s =
      "{\"t\":\"s\",\"at\":1761220000123,"
      "\"light\":{\"st\":\"red\",\"from\":1761219990000,\"to\":1761220012000,\"d\":220,\"adv\":48,\"turn\":\"left\"},"
      "\"cam\":{\"k\":\"fixed\",\"d\":340,\"vmax\":50,\"label\":\"Fester Blitzer\"},"
      "\"sec\":{\"vmax\":80,\"avg\":76.5},"
      "\"turn\":{\"k\":\"roundabout\",\"d\":300,\"road\":\"Herzogstra\xc3\x9f" "e\",\"exit\":2,\"eta\":1761220900000},"
      "\"future\":{\"x\":1}}";
  CHECK(proto::parse(s, strlen(s), m));
  CHECK(m.type == MsgType::Scene && m.scene.at == 1761220000123LL);
  CHECK(m.scene.light.present && m.scene.light.st == LightState::Red && m.scene.light.adv == 48);
  CHECK(m.scene.light.lane == Lane::Left && m.scene.light.to == 1761220012000LL);
  CHECK(m.scene.cam.present && m.scene.cam.kind == CamKind::Fixed && m.scene.cam.vmax == 50);
  CHECK(m.scene.sec.present && m.scene.sec.vmax == 80);
  CHECK(m.scene.turn.present && m.scene.turn.kind == TurnKind::Roundabout && m.scene.turn.exit == 2);
  CHECK(std::string(m.scene.turn.road) == "Herzogstra\xc3\x9f" "e");

  const char* s2 = "{\"t\":\"s\",\"at\":1,\"light\":{\"st\":\"green\",\"d\":90}}";
  CHECK(proto::parse(s2, strlen(s2), m));
  CHECK(m.scene.light.adv == -1 && m.scene.light.to == 0 && m.scene.light.lane == Lane::All);
  CHECK(!m.scene.cam.present && !m.scene.turn.present);

  const char* unknown = "{\"t\":\"wat\",\"a\":1}";
  CHECK(proto::parse(unknown, strlen(unknown), m) && m.type == MsgType::Unknown);
  CHECK(!proto::parse("{nope", 5, m));

  char out[128];
  proto::buildWelcome(out, sizeof(out), "0.1.0", "4F2A", true, 80, Layout::Hud);
  CHECK(std::string(out) ==
        "{\"t\":\"welcome\",\"fw\":\"0.1.0\",\"proto\":1,\"id\":\"4F2A\",\"fresh\":true,\"bright\":80,\"layout\":\"hud\",\"img\":false}");
  proto::buildDenied(out, sizeof(out), "4F2A");
  CHECK(std::string(out) == "{\"t\":\"denied\",\"id\":\"4F2A\"}");
  proto::buildStatus(out, sizeof(out), 60);
  CHECK(std::string(out) == "{\"t\":\"status\",\"bright\":60}");
  proto::buildInfo(out, sizeof(out), "0.1.0", "4F2A", true);
  CHECK(std::string(out) == "{\"fw\":\"0.1.0\",\"proto\":1,\"id\":\"4F2A\",\"paired\":true}");
}

void timeSync() {
  TimeSync t;
  // True offset 1000; latencies 40, 15, 90 ms: the offset follows the fastest message.
  t.sample(1000 + 100 - 40, 100);
  t.sample(1000 + 200 - 15, 200);
  CHECK(t.offset() == 985);
  t.sample(1000 + 300 - 90, 300);
  CHECK(t.offset() >= 984 && t.offset() <= 985);  // a late message barely moves it
  // Without better samples it sinks by at most ~1 ms per second.
  t.sample(1000 + 10300 - 90, 10300);
  CHECK(t.offset() >= 974 && t.offset() <= 976);
  // A clock jump on the phone is taken at once.
  t.sample(50000 + 10400, 10400);
  CHECK(t.offset() == 50000);
  t.sample(1000 + 10500, 10500);  // and back down by much more than latency could explain
  CHECK(t.offset() == 1000);

  // 2026-10-23 04:13 UTC is 06:13 in Germany (summer time), 2026-12-01 04:13 UTC is 05:13.
  ClockTime c = localClock(1792728780000LL, false, 0);
  CHECK(c.hour == 6 && c.minute == 13);
  c = localClock(1796098380000LL, false, 0);
  CHECK(c.hour == 5 && c.minute == 13);
  c = localClock(1792728780000LL, true, -240);
  CHECK(c.hour == 0 && c.minute == 13);
}

class TestPlatform : public Platform {
 public:
  std::string iconFor;  // the one app whose icon the display has
  bool hasIcon(const char* app) override { return !iconFor.empty() && iconFor == app; }
  std::string token;
  std::vector<std::string> sent;
  int disconnects = 0;
  int bright = -1;
  int rot = -1;
  int lang = -1;
  int layout = -1;
  bool paired = false;
  bool authorized = false;
  void send(const char* json, size_t len) override { sent.emplace_back(json, len); }
  void disconnect() override { disconnects++; }
  int panelBright = -1;
  float panelDim = -1;
  void setBrightness(int percent, float dim) override {
    panelBright = percent;
    panelDim = dim;
  }
  bool loadToken(char* out, size_t cap) override {
    snprintf(out, cap, "%s", token.c_str());
    return !token.empty();
  }
  void saveToken(const char* t) override { token = t; }
  void eraseToken() override { token.clear(); }
  int loadBrightness() override { return bright; }
  void saveBrightness(int b) override { bright = b; }
  int loadRotation() override { return rot; }
  void saveRotation(int d) override { rot = d; }
  int loadLang() override { return -1; }
  void saveLang(int l) override { lang = l; }
  int loadLayout() override { return layout; }
  void saveLayout(int l) override { layout = l; }
  void authorizationChanged(bool a) override { authorized = a; }
  void pairingChanged(bool p) override { paired = p; }
  void log(const char*) override {}
  Style style;
  bool haveStyle = false;
  bool loadStyle(Style& out) override {
    if (haveStyle) out = style;
    return haveStyle;
  }
  void saveStyle(const Style& s) override {
    style = s;
    haveStyle = true;
  }
  uint32_t bestRun = 0;
  uint32_t loadBestRun() override { return bestRun; }
  void saveBestRun(uint32_t ms) override { bestRun = ms; }
  bool noticeLink = false;
  std::vector<std::pair<uint32_t, bool>> actions;
  void setNoticeLink(bool on) override { noticeLink = on; }
  void noticeAction(uint32_t uid, bool positive) override { actions.emplace_back(uid, positive); }
};

Message parsed(const std::string& json) {
  Message m;
  proto::parse(json.data(), json.size(), m);
  return m;
}

void launch() {
  {
    // Standing a second, then 0 → 100 evenly in 4.3 s, 10 samples a second.
    LaunchTimer l;
    int64_t t = 1000;
    uint32_t got = 0;
    for (int i = 0; i < 15; i++, t += 100) CHECK(l.sample(t, 0) == 0);
    CHECK(l.phase() == LaunchTimer::Phase::Standing);
    const int64_t go = t;
    for (int i = 1; got == 0 && i < 80; i++) got = l.sample(go + i * 100, std::min(120.0f, i * 100 * 100.0f / 4300.0f));
    // The last standing sample is 100 ms before go: the run starts as 1 km/h is crossed (86 ms
    // after it), 100 is reached 4300 ms after go.
    CHECK(got >= 4300 && got <= 4325);
  }
  {
    // Lifting on the way: no run. Rolling off without a stop first: no run either.
    LaunchTimer l;
    int64_t t = 0;
    for (int i = 0; i < 15; i++, t += 100) l.sample(t, 0);
    uint32_t got = 0;
    float v = 0;
    for (int i = 0; i < 30; i++, t += 100) got |= l.sample(t, v += 3);
    for (int i = 0; i < 5; i++, t += 100) got |= l.sample(t, v -= 2);
    for (int i = 0; i < 40; i++, t += 100) got |= l.sample(t, v += 3);
    CHECK(got == 0);
    LaunchTimer m;
    m.sample(0, 0);
    m.sample(300, 0);
    got = 0;
    for (int i = 1; i < 60; i++) got |= m.sample(300 + i * 100, i * 3.0f);
    CHECK(got == 0);
  }
  {
    // Through the app: cfg turns it on; the run goes to the phone and is the best.
    TestPlatform p;
    p.token = "T1";
    App a(p, "4F2A");
    uint64_t now = 1000;
    a.begin(now);
    a.connected(now);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":5}"), now);
    a.message(parsed("{\"t\":\"cfg\",\"launch\":true}"), now);
    int64_t phone = 100000;
    auto v = [&](float kmh) {
      char m[96];
      snprintf(m, sizeof(m), "{\"t\":\"v\",\"now\":%lld,\"kmh\":%.2f}", static_cast<long long>(phone), kmh);
      a.message(parsed(m), now);
      a.tick(now);
      phone += 100;
      now += 100;
    };
    for (int i = 0; i < 15; i++) v(0);
    for (int i = 1; i <= 52; i++) v(std::min(110.0f, i * 2.0f));
    CHECK(p.sent.back().rfind("{\"t\":\"run\",\"ms\":", 0) == 0 && p.sent.back().find("\"best\":true") != std::string::npos);
    CHECK(p.bestRun >= 4940 && p.bestRun <= 4960);
    Frame f;
    a.frame(f, now);
    CHECK(f.launchMs == p.bestRun && f.launchBest);
  }
  {
    // With the intro on, it replaces the traffic light at power-up. Connected while it runs: the
    // greeting out of its flash, no second jump. Connected soon after: the greeting alone.
    for (const uint64_t connectAfter : {1000u, 3000u + 5000u}) {
      TestPlatform p;
      p.token = "T1";
      p.haveStyle = true;
      p.style.intro = true;
      App a(p, "4F2A");
      uint64_t now = 1000;
      a.begin(now);
      a.tick(now);
      CHECK(a.screen() == Screen::Intro);
      now += connectAfter;
      a.tick(now);
      a.connected(now);
      a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":5}"), now);
      a.tick(now);
      if (connectAfter < App::kIntroMs) {
        CHECK(a.screen() == Screen::Intro);
        now = 1000 + App::kIntroMs + 10;
        a.tick(now);
        Frame f;
        a.frame(f, now);
        CHECK(a.screen() == Screen::Welcome && f.afterIntro);
      } else {
        Frame f;
        a.frame(f, now);
        CHECK(a.screen() == Screen::Welcome && !f.afterIntro);
      }
    }
    // Without the intro: the traffic light as before.
    TestPlatform p;
    App a(p, "4F2A");
    a.begin(1000);
    a.tick(1000);
    CHECK(a.screen() == Screen::Boot);
  }
  {
    // The performance intro: before the greeting when set; driving off ends both.
    TestPlatform p;
    p.token = "T1";
    p.haveStyle = true;
    p.style.intro = true;
    App a(p, "4F2A");
    uint64_t now = 1000;
    a.begin(now);
    now += 2000;
    a.connected(now);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":5}"), now);
    a.tick(now);
    CHECK(a.screen() == Screen::Intro);
    now += App::kIntroMs + 50;
    a.tick(now);
    Frame f;
    a.frame(f, now);
    CHECK(a.screen() == Screen::Welcome && f.afterIntro);
    a.message(parsed("{\"t\":\"v\",\"now\":5,\"kmh\":20}"), now);
    a.tick(now);
    CHECK(a.screen() == Screen::Drive);
    a.message(parsed("{\"t\":\"cfg\",\"intro\":false}"), now);
    CHECK(!p.style.intro);
  }
  {
    // Charging: bat brings up the screen, a moving car or silence ends it.
    TestPlatform p;
    p.token = "T1";
    App a(p, "4F2A");
    uint64_t now = 1000;
    a.begin(now);
    a.connected(now);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":5}"), now);
    now += App::kWelcomeMs + 100;
    a.message(parsed("{\"t\":\"bat\",\"soc\":64.5,\"kw\":120,\"km\":330}"), now);
    a.message(parsed("{\"t\":\"v\",\"now\":5,\"kmh\":0}"), now);
    a.tick(now);
    CHECK(a.screen() == Screen::Charging);
    Frame f;
    a.frame(f, now);
    CHECK(std::fabs(f.soc - 64.5f) < 0.01f && std::fabs(f.chargeKw - 120) < 0.01f);
    now += App::kChargeStaleMs + 100;
    a.message(parsed("{\"t\":\"v\",\"now\":5,\"kmh\":0}"), now);
    a.tick(now);
    CHECK(a.screen() == Screen::Drive);
    a.message(parsed("{\"t\":\"bat\",\"soc\":65}"), now);
    a.tick(now);
    CHECK(a.screen() == Screen::Charging);
    a.message(parsed("{\"t\":\"bat\",\"on\":false}"), now);
    a.tick(now);
    CHECK(a.screen() == Screen::Drive);
  }
}

void app() {
  {
    // Fresh pairing; everything before welcome is ignored.
    TestPlatform p;
    App a(p, "4F2A");
    uint64_t now = 1000;
    a.begin(now);
    now += 2000;
    a.tick(now);
    CHECK(a.screen() == Screen::Waiting && !a.paired());
    a.connected(now);
    a.message(parsed("{\"t\":\"v\",\"now\":5,\"kmh\":50,\"lim\":50}"), now);
    a.tick(now);
    CHECK(a.screen() == Screen::Waiting);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"lang\":\"de\",\"now\":5}"), now);
    CHECK(p.token == "T1" && p.paired);
    CHECK(!p.sent.empty() && p.sent.back().find("\"fresh\":true") != std::string::npos);
    a.tick(now);
    CHECK(a.screen() == Screen::Paired);
    a.message(parsed("{\"t\":\"v\",\"now\":5,\"kmh\":50,\"lim\":50}"), now);
    now += 3000;
    a.tick(now);
    CHECK(a.screen() == Screen::Drive);
    // No v for > 3 s: link lost, still the HUD; after 20 more seconds the drive is over.
    now += 3500;
    a.tick(now);
    Frame f;
    a.frame(f, now);
    CHECK(f.screen == Screen::Drive && f.linkLost);
    now += 20500;
    a.tick(now);
    CHECK(a.screen() == Screen::Connected);
    // bye: standby.
    a.message(parsed("{\"t\":\"bye\"}"), now);
    a.tick(now);
    CHECK(a.screen() == Screen::Standby);
    // The phone goes away: standby stays (the clock runs on); it comes back: connected.
    a.disconnected(now);
    now += 1000;
    a.tick(now);
    CHECK(a.screen() == Screen::Standby);
    a.connected(now);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":5}"), now);
    a.tick(now);
    // Getting in: the greeting first, then connected.
    CHECK(a.screen() == Screen::Welcome);
    now += App::kWelcomeMs + 100;
    a.tick(now);
    CHECK(a.screen() == Screen::Connected);
  }
  {
    // The look: cfg sets theme, name and the surprises, the display keeps them.
    TestPlatform p;
    p.token = "T1";
    App a(p, "4F2A");
    uint64_t now = 1000;
    a.begin(now);
    now += 2000;
    a.connected(now);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":5}"), now);
    CHECK(p.sent.back().find("\"img\":false") != std::string::npos);
    a.message(parsed("{\"t\":\"cfg\",\"theme\":\"retro\",\"name\":\"Ren\xc3\xa9\",\"eggs\":true}"), now);
    CHECK(p.haveStyle && p.style.theme == Theme::Retro && std::string(p.style.name) == "Ren\xc3\xa9");
    a.message(parsed("{\"t\":\"cfg\",\"theme\":\"bogus\"}"), now);
    CHECK(a.style().theme == Theme::Classic && std::string(a.style().name) == "Ren\xc3\xa9");
    // A name cut in the middle of a character loses the half character.
    a.message(parsed("{\"t\":\"cfg\",\"name\":\"Aaaaaaaaaaaaaaaaaaaaaa\xc3\xa9\"}"), now);
    CHECK(std::string(a.style().name) == "Aaaaaaaaaaaaaaaaaaaaaa");
    // Restarted: the look comes back from storage.
    App b(p, "4F2A");
    b.begin(now);
    CHECK(b.style().theme == Theme::Classic && std::string(b.style().name) == "Aaaaaaaaaaaaaaaaaaaaaa");
    // Seven quick taps while parked: light speed. Too slow: nothing.
    now += App::kWelcomeMs + 100;
    a.tick(now);
    CHECK(a.screen() == Screen::Connected);
    for (int i = 0; i < 6; i++) {
      a.gesture(Gesture{GestureType::Tap}, now);
      now += 900;
      a.tick(now);
    }
    CHECK(a.egg() == Egg::None);
    for (int i = 0; i < 7; i++) {
      a.gesture(Gesture{GestureType::Tap}, now);
      now += 200;
      a.tick(now);
    }
    CHECK(a.egg() == Egg::Warp);
    // Off: no surprises.
    now += 6000;
    a.tick(now);
    a.message(parsed("{\"t\":\"cfg\",\"eggs\":false}"), now);
    for (int i = 0; i < 7; i++) {
      a.gesture(Gesture{GestureType::Tap}, now);
      now += 200;
      a.tick(now);
    }
    CHECK(a.egg() == Egg::None);
    // On again: 88 mph once per drive, 42 km/h held.
    a.message(parsed("{\"t\":\"cfg\",\"eggs\":true}"), now);
    a.message(parsed("{\"t\":\"v\",\"now\":5,\"kmh\":141.7}"), now);
    a.tick(now);
    CHECK(a.egg() == Egg::TimeTravel);
    for (int i = 0; i < 60; i++) {
      now += 100;
      a.message(parsed("{\"t\":\"v\",\"now\":5,\"kmh\":42.2}"), now);
      a.tick(now);
    }
    CHECK(a.egg() == Egg::Answer);
  }
  {
    // Same phone again: welcome without fresh. Another phone: denied, and ignored.
    TestPlatform p;
    p.token = "T1";
    App a(p, "4F2A");
    uint64_t now = 1000;
    a.begin(now);
    now += 2000;
    a.connected(now);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"lang\":\"de\",\"now\":5}"), now);
    CHECK(p.sent.back().find("\"fresh\":false") != std::string::npos);
    a.disconnected(now);
    a.connected(now);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T2\",\"lang\":\"de\",\"now\":5}"), now);
    CHECK(p.sent.back() == "{\"t\":\"denied\",\"id\":\"4F2A\"}");
    a.message(parsed("{\"t\":\"v\",\"now\":5,\"kmh\":50,\"lim\":50}"), now);
    a.tick(now);
    CHECK(a.screen() == Screen::Denied && p.token == "T1");
    // 3 s hold asks, a tap confirms: forgotten, and the phone is dropped so it says hello again.
    a.gesture(Gesture{GestureType::LongPress}, now);
    a.tick(now);
    Frame f;
    a.frame(f, now);
    CHECK(f.resetAsk);
    a.gesture(Gesture{GestureType::Tap}, now);
    CHECK(p.token.empty() && p.disconnects == 1 && !p.paired);
    a.disconnected(now);
    a.connected(now);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T2\",\"lang\":\"en\",\"now\":5}"), now);
    CHECK(p.token == "T2" && p.sent.back().find("\"fresh\":true") != std::string::npos);
  }
  {
    // The question times out; BOOT resets without asking. Brightness: swipe → status, cfg → stored.
    TestPlatform p;
    p.token = "T1";
    App a(p, "4F2A");
    uint64_t now = 1000;
    a.begin(now);
    a.connected(now);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":5}"), now);
    a.gesture(Gesture{GestureType::LongPress}, now);
    now += 5200;
    a.tick(now);
    Frame f;
    a.frame(f, now);
    CHECK(!f.resetAsk && p.token == "T1");
    a.gesture(Gesture{GestureType::BrightnessStep, -2}, now);
    a.gesture(Gesture{GestureType::SwipeEnd}, now);
    CHECK(a.brightness() == 60 && p.bright == 60);
    CHECK(p.sent.back() == "{\"t\":\"status\",\"bright\":60}");
    a.message(parsed("{\"t\":\"cfg\",\"bright\":3}"), now);
    CHECK(a.brightness() == 5 && p.bright == 5);
    // Rotation: applied at once, stored once the slider stops; wraps into 0..359.
    a.message(parsed("{\"t\":\"cfg\",\"rot\":-30}"), now);
    CHECK(a.rotation() == 330 && p.rot == -1);
    a.message(parsed("{\"t\":\"cfg\",\"rot\":725}"), now);
    a.tick(now + 400);
    CHECK(a.rotation() == 5 && p.rot == -1);
    a.tick(now + App::kRotationSaveMs + 10);
    CHECK(p.rot == 5);
    a.message(parsed("{\"t\":\"cfg\",\"bright\":40}"), now + App::kRotationSaveMs + 20);
    CHECK(a.rotation() == 5);
    // The language can change without a new hello (the app's own setting).
    a.message(parsed("{\"t\":\"cfg\",\"lang\":\"en\"}"), now);
    Frame lf;
    a.frame(lf, now);
    CHECK(lf.lang == Lang::En && p.lang == static_cast<int>(Lang::En));
    a.bootButtonHeld(now);
    CHECK(p.token.empty());
  }
  {
    // Distances run down with the speed; the light counts down on the phone's clock.
    TestPlatform p;
    p.token = "T1";
    App a(p, "4F2A");
    uint64_t now = 1000;
    const int64_t phone0 = 1792728780000LL;
    auto phone = [&] { return phone0 + static_cast<int64_t>(now); };
    a.begin(now);
    a.connected(now);
    char buf[300];
    snprintf(buf, sizeof(buf), "{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":%lld}",
             static_cast<long long>(phone()));
    a.message(parsed(buf), now);
    snprintf(buf, sizeof(buf), "{\"t\":\"v\",\"now\":%lld,\"kmh\":36,\"lim\":50}", static_cast<long long>(phone()));
    a.message(parsed(buf), now);
    snprintf(buf, sizeof(buf),
             "{\"t\":\"s\",\"at\":%lld,\"light\":{\"st\":\"red\",\"from\":%lld,\"to\":%lld,\"d\":200}}",
             static_cast<long long>(phone()), static_cast<long long>(phone() - 10000),
             static_cast<long long>(phone() + 10000));
    a.message(parsed(buf), now);
    for (int i = 0; i < 60; i++) {  // 2 s at 36 km/h = 10 m/s
      now += 33;
      if (i % 3 == 0) {
        snprintf(buf, sizeof(buf), "{\"t\":\"v\",\"now\":%lld,\"kmh\":36,\"lim\":50}", static_cast<long long>(phone()));
        a.message(parsed(buf), now);
      }
      a.tick(now);
    }
    Frame f;
    a.frame(f, now);
    CHECK(f.lightD > 178 && f.lightD < 182);
    CHECK(f.lightLeft > 7.9f && f.lightLeft < 8.1f);
    CHECK(f.lightPhase > 0.39f && f.lightPhase < 0.41f);
    // 0.2.18: 180 m at 36 km/h is 18 s away, more than kLightLeadS: no card yet.
    CHECK(f.primary == Card::None);

    // 0.2.18: the light's card comes kLightLeadS ahead at the speed (120..300 m), and stays once
    // shown, even when the car brakes for it; another light waits for its own reach.
    {
      auto at = [&](int kmh, int d, const char* st, long long from) {
        snprintf(buf, sizeof(buf), "{\"t\":\"v\",\"now\":%lld,\"kmh\":%d,\"lim\":50}",
                 static_cast<long long>(phone()), kmh);
        a.message(parsed(buf), now);
        snprintf(buf, sizeof(buf),
                 "{\"t\":\"s\",\"at\":%lld,\"light\":{\"st\":\"%s\",\"from\":%lld,\"to\":%lld,\"d\":%d}}",
                 static_cast<long long>(phone()), st, from, static_cast<long long>(phone() + 20000), d);
        a.message(parsed(buf), now);
        a.tick(now);
        Frame lf;
        a.frame(lf, now);
        return lf;
      };
      const long long began = static_cast<long long>(phone() - 10000);
      CHECK(at(50, 240, "red", began).primary == Card::None);   // 50 km/h: 208 m
      CHECK(at(50, 200, "red", began).primary == Card::Light);
      Frame braking = at(15, 150, "red", began);                // 15 km/h would be 120 m
      CHECK(braking.primary == Card::Light);
      // The phone dates the same red phase later (a new forecast): the ring keeps its begin.
      Frame later = at(15, 140, "red", static_cast<long long>(phone() - 1000));
      CHECK(later.primary == Card::Light && later.lightPhase < braking.lightPhase + 0.01f);
      // Passed; the next light is 280 m on: at 15 km/h not yet, at 100 km/h (300 m) it is.
      CHECK(at(15, 280, "green", began).primary == Card::None);
      CHECK(at(100, 280, "green", began).primary == Card::Light);
      CHECK(at(100, 400, "green", began).primary == Card::None);  // yet another one, farther
      a.message(parsed("{\"t\":\"s\",\"at\":5}"), now);
    }

    // 0.2.16: a camera counting down while the phone's figures wobble by GPS noise. Measured at
    // the fix a second before each scene, ±8 m: the glass only ever counts down.
    auto drive = [&](int ms) {
      for (int t = 0; t < ms; t += 33) {
        now += 33;
        if ((t / 33) % 3 == 0) {
          snprintf(buf, sizeof(buf), "{\"t\":\"v\",\"now\":%lld,\"kmh\":36,\"lim\":50}", static_cast<long long>(phone()));
          a.message(parsed(buf), now);
        }
        a.tick(now);
      }
    };
    float truth = 300;  // metres to the camera right now
    float lowest = 1e9f;
    bool rose = false;
    const float noise[] = {8, -6, 7, 0, -8, 5, 8, -3, 6, -7, 4, 8, -5};
    for (int k = 0; k < 13; k++) {
      // The fix was a second ago: then the camera was 10 m farther. Plus the noise.
      const float measured = truth + 10 + noise[k];
      snprintf(buf, sizeof(buf), "{\"t\":\"s\",\"at\":%lld,\"cam\":{\"k\":\"fixed\",\"d\":%d,\"vmax\":50}}",
               static_cast<long long>(phone() - 1000), static_cast<int>(measured));
      a.message(parsed(buf), now);
      a.frame(f, now);
      if (f.camD > lowest + 0.5f) rose = true;
      lowest = std::min(lowest, f.camD);
      CHECK(std::fabs(f.camD - truth) < 12);
      for (int step = 0; step < 4; step++) {
        const uint64_t before = now;
        drive(500);
        truth -= 10.0f * static_cast<float>(now - before) / 1000.0f;  // 36 km/h
        a.frame(f, now);
        if (f.camD > lowest + 0.5f) rose = true;
        lowest = std::min(lowest, f.camD);
      }
    }
    CHECK(!rose);
    // Passed it, the next one 30 m on: that is new, no hold.
    snprintf(buf, sizeof(buf), "{\"t\":\"s\",\"at\":%lld,\"cam\":{\"k\":\"fixed\",\"d\":2,\"vmax\":50}}",
             static_cast<long long>(phone()));
    a.message(parsed(buf), now);
    snprintf(buf, sizeof(buf), "{\"t\":\"s\",\"at\":%lld,\"cam\":{\"k\":\"fixed\",\"d\":30,\"vmax\":50}}",
             static_cast<long long>(phone()));
    a.message(parsed(buf), now);
    a.frame(f, now);
    CHECK(f.camD > 28);
    // A different camera farther away: shown as it is.
    snprintf(buf, sizeof(buf), "{\"t\":\"s\",\"at\":%lld,\"cam\":{\"k\":\"mobile\",\"d\":45,\"vmax\":30}}",
             static_cast<long long>(phone()));
    a.message(parsed(buf), now);
    a.frame(f, now);
    CHECK(f.camD > 43);
  }
}

void bulkTransfers() {
  // Chunk header: id, then the offset little endian.
  const uint8_t w[] = {7, 0x00, 0x40, 0x01, 0x00, 'a', 'b'};
  bulk::Chunk ch;
  CHECK(bulk::parseChunk(w, sizeof(w), ch) && ch.id == 7 && ch.offset == 0x14000 && ch.len == 2);
  CHECK(!bulk::parseChunk(w, 4, ch));

  bulk::Slot slot;
  CHECK(slot.offer(0, 10) == bulk::Slot::Verdict::Drop);  // nothing announced
  slot.begin(7, 40000);
  uint32_t ack = 0;
  CHECK(slot.offer(0, 10000) == bulk::Slot::Verdict::Take && slot.next() == 10000);
  CHECK(!slot.stored(10000, ack));
  CHECK(slot.offer(10000, 10000) == bulk::Slot::Verdict::Take);
  CHECK(slot.stored(20000, ack) && ack == 16384);  // a 16 KiB boundary crossed
  CHECK(!slot.stored(20000, ack));                 // ... only once
  // A gap: one request for the rest, then silence until the bytes flow again.
  CHECK(slot.offer(25000, 500) == bulk::Slot::Verdict::AskFrom && slot.next() == 20000);
  CHECK(slot.offer(25500, 500) == bulk::Slot::Verdict::Drop);
  CHECK(slot.offer(10000, 500) == bulk::Slot::Verdict::Drop);  // a repeat of what is in
  CHECK(slot.offer(20000, 15000) == bulk::Slot::Verdict::Take);
  CHECK(slot.offer(36000, 10) == bulk::Slot::Verdict::AskFrom);  // a new gap asks again
  CHECK(slot.offer(35000, 6000) == bulk::Slot::Verdict::Drop);   // beyond the size
  CHECK(slot.offer(35000, 5000) == bulk::Slot::Verdict::Take && slot.received());
  CHECK(slot.stored(35000, ack) && ack == 32768);
  CHECK(slot.stored(40000, ack) && ack == 40000);  // and once more when the last byte is in
  CHECK(!slot.stored(40000, ack));
}

void parsing02() {
  Message m;
  const char* v = "{\"t\":\"v\",\"now\":1761220000123,\"kmh\":48.2,\"lim\":50,\"lat\":51.214231,\"lon\":6.782815,\"hdg\":87.5}";
  CHECK(proto::parse(v, strlen(v), m));
  // ArduinoJson parses numbers with few digits in float: 6.782815 comes back 6.7828145 (3 cm).
  // Below 16.78° that is at most ~1e-6° (~10 cm), far under a map pixel.
  CHECK(m.hasPos && std::fabs(m.lat - 51.214231) < 1e-9 && std::fabs(m.lon - 6.782815) < 2e-6);
  CHECK(m.hasHdg && std::fabs(m.hdg - 87.5f) < 1e-4f);
  const char* bad = "{\"t\":\"v\",\"kmh\":5,\"lat\":951.2,\"lon\":6.7}";
  CHECK(proto::parse(bad, strlen(bad), m) && !m.hasPos);
  const char* cfg = "{\"t\":\"cfg\",\"tilt\":false}";
  CHECK(proto::parse(cfg, strlen(cfg), m) && m.hasTilt && !m.tilt && m.bright == -1);
  CHECK(m.rot == -1);
  const char* chg = "{\"t\":\"chg\",\"st\":[[51.2142,6.7828,3],[51.2150,6.7801,0,4],[95,6,1],[51.2,6.7,-2,1],[51.2,6.7]]}";
  CHECK(proto::parse(chg, strlen(chg), m) && m.type == MsgType::Chargers && m.chargers.count == 3);
  CHECK(m.chargers.st[0].free == 3 && m.chargers.st[0].total == -1);
  CHECK(m.chargers.st[1].free == 0 && m.chargers.st[1].total == 4);
  CHECK(m.chargers.st[2].free == 0 && m.chargers.st[2].total == 1);
  const char* noChg = "{\"t\":\"chg\",\"st\":[]}";
  CHECK(proto::parse(noChg, strlen(noChg), m) && m.type == MsgType::Chargers && m.chargers.count == 0);
  {
    // The push's rotation: turned 90° clockwise, the frame's top shows on the right; a touch
    // there maps back to the top. The corners outside the glass stay black.
    constexpr int n = 466;
    std::vector<uint16_t> src(n * n), dst(n * n, 0xFFFF);
    for (int i = 0; i < n * n; i++) src[i] = static_cast<uint16_t>((static_cast<uint32_t>(i) * 2654435761u) >> 16);
    const gfx::Rotation r90(90);
    gfx::rotateRows(src.data(), n, n, r90, 0, n, dst.data());
    const int pts[][2] = {{233, 233}, {400, 233}, {233, 50}, {100, 300}, {300, 440}};
    for (const auto& q : pts) CHECK(dst[q[1] * n + q[0]] == src[(n - 1 - q[0]) * n + q[1]]);
    CHECK(dst[0] == 0 && dst[n - 1] == 0 && dst[n * n - 1] == 0);
    int x = 400, y = 233;
    gfx::unrotatePoint(r90, n, n, x, y);
    CHECK(x == 233 && y == 65);
    std::vector<uint16_t> back(n * n);
    gfx::rotateRows(src.data(), n, n, gfx::Rotation(0), 0, n, back.data());
    CHECK(back[233 * n + 233] == src[233 * n + 233] && back[50 * n + 233] == src[50 * n + 233]);
    CHECK(gfx::Rotation(-90).degrees == 270 && gfx::Rotation(720).degrees == 0);
  }
  const char* ota = "{\"t\":\"ota\",\"op\":\"begin\",\"id\":7,\"size\":1360624,\"sha256\":\"9f0c\",\"version\":\"0.2.1\"}";
  CHECK(proto::parse(ota, strlen(ota), m) && m.type == MsgType::Ota && m.op == TransferOp::Begin);
  CHECK(m.id == 7 && m.size == 1360624 && std::string(m.sha256) == "9f0c" && std::string(m.version) == "0.2.1");
  const char* map = "{\"t\":\"map\",\"op\":\"begin\",\"id\":8,\"size\":81234,\"w\":1024,\"h\":1024,\"lat\":51.2142,\"lon\":6.7828,\"mpp\":1.2}";
  CHECK(proto::parse(map, strlen(map), m) && m.type == MsgType::Map && m.w == 1024 && m.h == 1024);
  CHECK(m.hasPos && std::fabs(m.mpp - 1.2f) < 1e-5f && m.size == 81234);
  const char* clr = "{\"t\":\"route\",\"op\":\"clear\"}";
  CHECK(proto::parse(clr, strlen(clr), m) && m.type == MsgType::Route && m.op == TransferOp::Clear);

  char out[128];
  const Layout lm = Layout::Map;
  proto::buildStatus(out, sizeof(out), -1, &lm);
  CHECK(std::string(out) == "{\"t\":\"status\",\"layout\":\"map\"}");
  proto::buildBulkGot(out, sizeof(out), 7, 49152);
  CHECK(std::string(out) == "{\"t\":\"bulk\",\"id\":7,\"got\":49152}");
  proto::buildBulkFrom(out, sizeof(out), 7, 32768);
  CHECK(std::string(out) == "{\"t\":\"bulk\",\"id\":7,\"from\":32768}");
  proto::buildTransferState(out, sizeof(out), "ota", "error", 7, "sha256 mismatch");
  CHECK(std::string(out) == "{\"t\":\"ota\",\"st\":\"error\",\"id\":7,\"err\":\"sha256 mismatch\"}");
  proto::buildTransferState(out, sizeof(out), "map", "ready", 8);
  CHECK(std::string(out) == "{\"t\":\"map\",\"st\":\"ready\",\"id\":8}");
}

void nav() {
  Nav n;
  const double lat0 = 51.2211, lon0 = 6.7841;
  uint64_t now = 1000;
  n.fix(lat0, lon0, true, 90.0f, now);
  CHECK(n.valid() && n.lat() == lat0 && n.lon() == lon0 && n.hdg() == 90.0f);
  // Repeats of the fix: it runs on with the speed (36 km/h east = 10 m/s).
  for (int i = 0; i < 10; i++) {
    now += 100;
    n.fix(lat0, lon0, true, 90.0f, now);
    n.tick(now, 36.0f, true);
  }
  double e, nn;
  geoToLocal(lat0, lon0, n.lat(), n.lon(), e, nn);
  CHECK(e > 9.5 && e < 10.5 && std::fabs(nn) < 0.01);
  // The next fix says 12 m east: no jump - the drawn place eases over.
  double lat1, lon1;
  localToGeo(lat0, lon0, 12.0, 0.0, lat1, lon1);
  const double drawnLat = n.lat(), drawnLon = n.lon();
  n.fix(lat1, lon1, true, 90.0f, now);
  CHECK(std::fabs(n.lat() - drawnLat) < 1e-9 && std::fabs(n.lon() - drawnLon) < 1e-9);
  for (int i = 0; i < 20; i++) {
    now += 100;
    n.tick(now, 36.0f, true);
  }
  geoToLocal(lat0, lon0, n.lat(), n.lon(), e, nn);
  CHECK(e > 12.0 + 20.0 - 0.2 && e < 12.0 + 20.0 + 0.1);  // 12 m + 2 s × 10 m/s, the −2 m eased away
  // Without new fixes it stops running on 2.5 s after the last one.
  for (int i = 0; i < 10; i++) {
    now += 100;
    n.tick(now, 36.0f, true);
  }
  const double before = n.lon();
  for (int i = 0; i < 20; i++) {
    now += 100;
    n.tick(now, 36.0f, true);
  }
  CHECK(std::fabs(n.lon() - before) < 1e-6);
  // A jump of a kilometre is taken at once; the heading still turns smoothly (90° → 0°).
  double lat2, lon2;
  localToGeo(lat0, lon0, 0.0, 1000.0, lat2, lon2);
  n.fix(lat2, lon2, true, 0.0f, now);
  CHECK(std::fabs(n.lat() - lat2) < 1e-9 && std::fabs(n.hdg() - 90.0f) < 1e-3f);
  for (int i = 0; i < 30; i++) {
    now += 100;
    n.tick(now, 0.0f, true);
  }
  CHECK(n.hdg() < 1.0f || n.hdg() > 359.0f);
  // A turned heading on a repeated fix eases in too.
  n.fix(lat2, lon2, true, 90.0f, now);
  CHECK(n.hdg() < 1.0f || n.hdg() > 359.0f);
  for (int i = 0; i < 10; i++) {
    now += 100;
    n.tick(now, 0.0f, true);
  }
  CHECK(n.hdg() > 80.0f && n.hdg() < 90.0f);
}

void mapGeometry() {
  MapImage m;
  static uint16_t px[16];
  m.px = px;
  m.w = 1024;
  m.h = 1024;
  m.lat = 51.2211;
  m.lon = 6.7841;
  m.mpp = 1.6f;
  float mx, my;
  CHECK(ui::carOnImage(m, m.lat, m.lon, mx, my) && mx == 512.0f && my == 512.0f);
  double lat, lon;
  localToGeo(m.lat, m.lon, 160.0, -320.0, lat, lon);  // 100 px east, 200 px south
  CHECK(ui::carOnImage(m, lat, lon, mx, my) && std::fabs(mx - 612.0f) < 0.05f && std::fabs(my - 712.0f) < 0.05f);
  localToGeo(m.lat, m.lon, 900.0, 0.0, lat, lon);  // off the image
  CHECK(!ui::carOnImage(m, lat, lon, mx, my));
  CHECK(mapIndex(0, 0, 1024) == 0 && mapIndex(15, 15, 1024) == 255 && mapIndex(16, 0, 1024) == 256);
  CHECK(mapIndex(0, 16, 1024) == 65 * 256);  // a row of tiles holds 64 + 1 spare tiles
  // Ahead of the car (heading east: +x on the image) is up on the glass, flat and tilted.
  for (bool tilt : {false, true}) {
    ui::MapCamera cam;
    cam.carX = 500;
    cam.carY = 500;
    cam.hdg = 90;
    cam.tilt = tilt;
    float sx, sy, sc;
    CHECK(ui::project(cam, 600, 500, sx, sy, sc) && sy < cam.cy - 10 && std::fabs(sx - cam.cx) < 0.01f);
    CHECK(ui::project(cam, 500, 600, sx, sy, sc) && sx > cam.cx + 10);  // south = right when driving east
    CHECK(ui::project(cam, 500, 500, sx, sy, sc) && std::fabs(sx - cam.cx) < 0.01f && std::fabs(sy - cam.cy) < 0.01f);
  }
}

void app02() {
  {
    // welcome names the layout; taps cycle hud → light → focus → map → clock → hud and each
    // change is reported.
    TestPlatform p;
    p.token = "T1";
    App a(p, "4F2A");
    uint64_t now = 1000;
    a.begin(now);
    a.connected(now);
    CHECK(!p.authorized);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":5}"), now);
    CHECK(p.authorized && p.sent.back().find("\"layout\":\"hud\"") != std::string::npos);
    a.message(parsed("{\"t\":\"v\",\"now\":5,\"kmh\":30,\"lim\":50,\"lat\":51.2,\"lon\":6.7,\"hdg\":10}"), now);
    now += 2500;
    a.message(parsed("{\"t\":\"v\",\"now\":5,\"kmh\":30,\"lim\":50,\"lat\":51.2,\"lon\":6.7,\"hdg\":10}"), now);
    a.tick(now);
    CHECK(a.screen() == Screen::Drive);
    a.gesture(Gesture{GestureType::Tap}, now);
    CHECK(a.layout() == Layout::Light && p.sent.back() == "{\"t\":\"status\",\"layout\":\"light\"}");
    CHECK(p.layout == static_cast<int>(Layout::Light));
    {
      // The light layout: a light 350 m ahead (beyond the HUD's reach) comes first, before a
      // camera that the HUD would show first; the camera becomes the second card.
      a.message(parsed("{\"t\":\"s\",\"at\":5,\"cam\":{\"k\":\"fixed\",\"d\":800,\"vmax\":50},"
                       "\"light\":{\"st\":\"red\",\"d\":350}}"), now);
      Frame lf;
      a.frame(lf, now);
      CHECK(lf.primary == Card::Light && lf.secondary == Card::Camera);
      a.message(parsed("{\"t\":\"s\",\"at\":5,\"light\":{\"st\":\"red\",\"d\":450}}"), now);
      a.frame(lf, now);
      CHECK(lf.primary == Card::None);
      a.message(parsed("{\"t\":\"s\",\"at\":5}"), now);
    }
    a.gesture(Gesture{GestureType::Tap}, now);
    CHECK(a.layout() == Layout::Focus && p.sent.back() == "{\"t\":\"status\",\"layout\":\"focus\"}");
    a.gesture(Gesture{GestureType::Tap}, now);
    CHECK(a.layout() == Layout::Map && p.layout == static_cast<int>(Layout::Map));
    a.tick(now);
    Frame f;
    a.frame(f, now);
    CHECK(f.layout == Layout::Map && f.hasPose && std::fabs(f.lat - 51.2) < 1e-6);
    a.message(parsed("{\"t\":\"cfg\",\"tilt\":false}"), now);
    a.frame(f, now);
    CHECK(!f.tilt);
    a.gesture(Gesture{GestureType::Tap}, now);
    CHECK(a.layout() == Layout::Clock && p.sent.back() == "{\"t\":\"status\",\"layout\":\"clock\"}");
    a.gesture(Gesture{GestureType::Tap}, now);
    CHECK(a.layout() == Layout::Hud);
    // The app sets the layout too (its "clock all the time" setting).
    a.message(parsed("{\"t\":\"cfg\",\"layout\":\"clock\"}"), now);
    CHECK(a.layout() == Layout::Clock && p.layout == static_cast<int>(Layout::Clock));
    a.disconnected(now);
    CHECK(!p.authorized);
  }
#ifdef MONAV_DEV_TOKEN
  {
    // Development builds: the test client's token gets a welcome without touching the pairing,
    // and may set the layout.
    TestPlatform p;
    p.token = "T1";
    App a(p, "4F2A");
    uint64_t now = 1000;
    a.begin(now);
    a.connected(now);
    a.message(parsed(std::string("{\"t\":\"hello\",\"proto\":1,\"token\":\"") + MONAV_DEV_TOKEN + "\",\"now\":5}"), now);
    CHECK(p.authorized && p.token == "T1" && p.sent.back().find("\"welcome\"") != std::string::npos);
    a.message(parsed("{\"t\":\"dev\",\"layout\":\"map\"}"), now);
    CHECK(a.layout() == Layout::Map);
    // An ordinary phone may not.
    a.disconnected(now);
    a.connected(now);
    a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":5}"), now);
    a.message(parsed("{\"t\":\"dev\",\"layout\":\"hud\"}"), now);
    CHECK(a.layout() == Layout::Map);
  }
#endif
}

/** ANCS: the wire format and what the app makes of notifications. */
void notices() {
  // Notification Source: Added, Important, Social, 1 waiting, uid 0x01020304.
  const uint8_t src[8] = {0, 2, 4, 1, 4, 3, 2, 1};
  ancs::SourceEvent ev;
  CHECK(ancs::parseSource(src, 8, ev));
  CHECK(ev.event == ancs::EventId::Added && ev.category == ancs::Category::Social && ev.uid == 0x01020304);
  CHECK(!ancs::parseSource(src, 7, ev));

  uint8_t cmd[32];
  const size_t n = ancs::buildGetNotification(cmd, sizeof(cmd), 0x01020304);
  CHECK(n == 17 && cmd[0] == 0 && cmd[1] == 4 && cmd[4] == 1 && cmd[5] == 0);
  CHECK(ancs::buildAction(cmd, sizeof(cmd), 7, false) == 6 && cmd[0] == 2 && cmd[1] == 7 && cmd[5] == 1);

  // A Data Source answer in two packets: app id, title, subtitle, message (with an emoji, typographic
  // quotes and a bidi isolate as iOS sends them), action labels.
  std::vector<uint8_t> answer = {0, 4, 3, 2, 1};
  auto attr = [&](uint8_t id, const std::string& v) {
    answer.push_back(id);
    answer.push_back(static_cast<uint8_t>(v.size()));
    answer.push_back(static_cast<uint8_t>(v.size() >> 8));
    answer.insert(answer.end(), v.begin(), v.end());
  };
  attr(0, "net.whatsapp.WhatsApp");
  attr(1, "\xe2\x81\xa8" "Anna\xe2\x81\xa9");
  attr(2, "");
  attr(3, "Bin gleich da \xf0\x9f\x9a\x97 \xe2\x80\x9eok\xe2\x80\x9c?\n\nJa");
  attr(6, "");
  attr(7, "Clear");
  ancs::Response r;
  r.beginNotification(0x01020304);
  CHECK(r.feed(answer.data(), 20) == ancs::Response::Result::More);
  CHECK(r.feed(answer.data() + 20, answer.size() - 20) == ancs::Response::Result::Done);
  CHECK(std::string(r.notice().app) == "net.whatsapp.WhatsApp");
  CHECK(std::string(r.notice().title) == "Anna");
  CHECK(std::string(r.notice().message) == "Bin gleich da \xe2\x80\x9eok\xe2\x80\x9c? Ja");
  CHECK(std::string(r.notice().negative) == "Clear");

  // The app's display name.
  std::vector<uint8_t> app = {1};
  const std::string id = "net.whatsapp.WhatsApp";
  app.insert(app.end(), id.begin(), id.end());
  app.push_back(0);
  app.push_back(0);
  app.push_back(8);
  app.push_back(0);
  const std::string name = "WhatsApp";
  app.insert(app.end(), name.begin(), name.end());
  r.beginApp(id.c_str());
  CHECK(r.feed(app.data(), app.size()) == ancs::Response::Result::Done && std::string(r.appName()) == "WhatsApp");

  // Text cut at the end never splits a character.
  char small[6];
  ancs::cleanText("abcd\xc3\xa4\xc3\xb6", 8, small, sizeof(small));
  CHECK(std::string(small) == "abcd");

  // cfg.ntf / ntfText / ntfFull.
  Message m = parsed("{\"t\":\"cfg\",\"ntf\":\"calls\",\"ntfText\":true,\"ntfFull\":true}");
  CHECK(m.hasNotices && m.notices == NoticeMode::Calls && m.hasNoticeText && m.noticeText && m.hasNoticeFull);
  m = parsed("{\"t\":\"icon\",\"op\":\"begin\",\"id\":5,\"size\":900,\"w\":192,\"h\":192,\"app\":\"a.b\"}");
  CHECK(m.type == MsgType::Icon && m.op == TransferOp::Begin && std::string(m.app) == "a.b" && m.w == 192);

  // The app: link only while welcomed and wanted; calls only; the queue; a call first; accept on the glass.
  TestPlatform p;
  p.token = "tok";
  App a(p, "4F2A");
  uint64_t now = 1000;
  a.begin(now);
  a.connected(now);
  a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"tok\"}"), now);
  CHECK(!p.noticeLink);
  a.message(parsed("{\"t\":\"cfg\",\"ntf\":\"calls\"}"), now);
  CHECK(p.noticeLink);
  auto notice = [](uint32_t uid, ancs::Category c, const char* app) {
    ancs::Notice n;
    n.uid = uid;
    n.category = c;
    snprintf(n.app, sizeof(n.app), "%s", app);
    snprintf(n.title, sizeof(n.title), "T%u", static_cast<unsigned>(uid));
    return n;
  };
  now += 5000;
  a.tick(now);
  a.notice(notice(1, ancs::Category::Social, "x.chat"), false, now);
  CHECK(!a.noticeShowing());  // calls only
  a.message(parsed("{\"t\":\"cfg\",\"ntf\":\"all\"}"), now);
  const size_t sentBefore = p.sent.size();
  a.notice(notice(2, ancs::Category::Social, "x.chat"), false, now);
  // 0.2.15: it waits for its icon — the phone has none, so it comes at once after all.
  CHECK(!a.noticeShowing());
  CHECK(p.sent.size() == sentBefore + 1 && p.sent.back().find("icon?") != std::string::npos);
  a.tick(now += 33);
  CHECK(!a.noticeShowing());
  a.message(parsed("{\"t\":\"icon\",\"op\":\"missing\",\"app\":\"x.chat\"}"), now);
  a.tick(now += 33);
  CHECK(a.noticeShowing());
  a.notice(notice(3, ancs::Category::Email, "x.chat"), false, now);  // queued, no second icon request
  CHECK(p.sent.size() == sentBefore + 1);
  ancs::Notice pre = notice(4, ancs::Category::Social, "x.chat");
  pre.flags = ancs::flag::kPreExisting;
  a.notice(pre, false, now);
  Frame f;
  a.frame(f, now);
  CHECK(f.notice.style == Frame::Notice::Style::Full && std::string(f.notice.title) == "T2" && f.notice.waiting == 1);
  // A call comes first; tapping its accept button accepts it.
  a.notice(notice(9, ancs::Category::IncomingCall, "com.apple.mobilephone"), false, now);
  a.frame(f, now);
  CHECK(f.notice.call && std::string(f.notice.title) == "T9" && f.notice.waiting == 2);
  a.gesture(Gesture{GestureType::Tap, 0, static_cast<int>(233 + kCallButtonDx), static_cast<int>(kCallButtonY)}, now);
  CHECK(p.actions.size() == 1 && p.actions[0].first == 9 && p.actions[0].second);
  for (int i = 0; i < 20; i++) a.tick(now += 33);
  a.frame(f, now);
  CHECK(!f.notice.call && std::string(f.notice.title) == "T2");
  // Driving: small; with ntfFull large.
  for (int i = 0; i < 400; i++) a.tick(now += 33);
  a.message(parsed("{\"t\":\"v\",\"kmh\":80}"), now);
  for (int i = 0; i < 400; i++) {
    a.tick(now += 33);
    if (i % 3 == 0) a.message(parsed("{\"t\":\"v\",\"kmh\":80}"), now);
  }
  a.notice(notice(11, ancs::Category::Social, "x.chat"), false, now);
  a.tick(now += 33);
  a.frame(f, now);
  CHECK(f.notice.style == Frame::Notice::Style::Compact);
  a.noticeRemoved(11, now);
  for (int i = 0; i < 20; i++) a.tick(now += 33);
  a.message(parsed("{\"t\":\"cfg\",\"ntfFull\":true}"), now);
  a.notice(notice(12, ancs::Category::Social, "x.chat"), false, now);
  a.frame(f, now);
  CHECK(f.notice.style == Frame::Notice::Style::Full);
  a.noticeRemoved(12, now);
  for (int i = 0; i < 20; i++) a.tick(now += 33);
  // An icon on its way: the notification waits until it is there ...
  a.notice(notice(13, ancs::Category::Social, "y.mail"), false, now);
  a.tick(now += 500);
  CHECK(!a.noticeShowing());
  p.iconFor = "y.mail";
  a.tick(now += 33);
  CHECK(a.noticeShowing());
  a.noticeRemoved(13, now);
  for (int i = 0; i < 20; i++) a.tick(now += 33);
  // ... or at most kIconWaitMs; and taken back while waiting, it never shows.
  a.notice(notice(14, ancs::Category::Social, "z.news"), false, now);
  a.tick(now += App::kIconWaitMs - 100);
  CHECK(!a.noticeShowing());
  a.tick(now += 200);
  CHECK(a.noticeShowing());
  a.noticeRemoved(14, now);
  for (int i = 0; i < 20; i++) a.tick(now += 33);
  a.notice(notice(15, ancs::Category::Social, "w.other"), false, now);
  a.noticeRemoved(15, now);
  a.tick(now += App::kIconWaitMs + 100);
  CHECK(!a.noticeShowing());
  // Gone with the connection.
  a.disconnected(now);
  CHECK(!p.noticeLink);
}

}  // namespace

void tolerance() {
  // cfg.tol (0.2.13): percent over the limit that still counts as fine.
  Message m;
  const char* c = "{\"t\":\"cfg\",\"tol\":10}";
  CHECK(proto::parse(c, strlen(c), m));
  CHECK(m.type == MsgType::Config && m.hasTolerance && m.tolerance == 10);
  const char* big = "{\"t\":\"cfg\",\"tol\":400}";
  CHECK(proto::parse(big, strlen(big), m) && m.tolerance == 50);
  const char* none = "{\"t\":\"cfg\",\"eggs\":true}";
  CHECK(proto::parse(none, strlen(none), m) && !m.hasTolerance);

  CHECK(allowedKmh(50, 0) == 50);
  CHECK(allowedKmh(50, 10) == 55);
  CHECK(allowedKmh(30, 10) == 33);
  CHECK(allowedKmh(100, 15) == 115);
  CHECK(allowedKmh(0, 10) == 0);
}

void noLimit() {
  // An unrestricted road (0.2.14): -1, and the Int.max older apps sent, mean no limit at all —
  // never a number that wrapped around.
  Message m;
  const char* minus = "{\"t\":\"v\",\"now\":1,\"kmh\":180,\"lim\":-1}";
  CHECK(proto::parse(minus, strlen(minus), m) && m.lim == kNoLimit);
  const char* huge = "{\"t\":\"v\",\"now\":1,\"kmh\":180,\"lim\":9223372036854775807}";
  CHECK(proto::parse(huge, strlen(huge), m) && m.lim == kNoLimit);
  const char* big = "{\"t\":\"v\",\"now\":1,\"kmh\":180,\"lim\":2147483648}";
  CHECK(proto::parse(big, strlen(big), m) && m.lim == kNoLimit);
  const char* real = "{\"t\":\"v\",\"now\":1,\"kmh\":118,\"lim\":130}";
  CHECK(proto::parse(real, strlen(real), m) && m.lim == 130);
  const char* none = "{\"t\":\"v\",\"now\":1,\"kmh\":50}";
  CHECK(proto::parse(none, strlen(none), m) && m.lim == 0);
  const char* cam = "{\"t\":\"s\",\"cam\":{\"k\":\"fixed\",\"d\":300,\"vmax\":9223372036854775807,\"label\":\"x\"}}";
  CHECK(proto::parse(cam, strlen(cam), m) && m.scene.cam.present && m.scene.cam.vmax == 0);
}

void tripAndShift() {
  // `p` (0.2.16): the car in P.
  Message m;
  const char* p = "{\"t\":\"v\",\"now\":1,\"kmh\":0,\"p\":true}";
  CHECK(proto::parse(p, strlen(p), m) && m.park);
  const char* np = "{\"t\":\"v\",\"now\":1,\"kmh\":0}";
  CHECK(proto::parse(np, strlen(np), m) && !m.park);

  TestPlatform pl;
  pl.token = "T1";
  App a(pl, "4F2A");
  uint64_t now = 1000;
  a.begin(now);
  a.connected(now);
  a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\"}"), now);
  auto drive = [&](float kmh, int ms, bool park = false) {
    char buf[96];
    for (int t = 0; t < ms; t += 100) {
      snprintf(buf, sizeof(buf), "{\"t\":\"v\",\"kmh\":%.1f%s}", kmh, park ? ",\"p\":true" : "");
      a.message(parsed(buf), now);
      for (int k = 0; k < 3; k++) a.tick(now += 33);
      now += 1;
    }
  };
  Frame f;
  // 72 km/h for 60 s = 1.2 km, 30 s standing, then P.
  drive(72, 60000);
  drive(0, 30000);
  a.frame(f, now);
  CHECK(f.trip.show == 0);
  drive(0, 500, true);
  a.frame(f, now);
  CHECK(f.trip.show > 0);
  CHECK(f.trip.km > 1.15f && f.trip.km < 1.25f);
  CHECK(f.trip.minutes == 2);                          // 90 s, rounded
  CHECK(f.trip.avgKmh > 70 && f.trip.avgKmh < 74);     // the standing does not count
  CHECK(f.trip.maxKmh > 71 && f.trip.maxKmh < 73);
  // A tap takes it away.
  a.gesture(Gesture{GestureType::Tap}, now);
  a.frame(f, now);
  CHECK(f.trip.show == 0);
  // Out of P again: a new trip; too short for a summary.
  drive(30, 30000);  // 250 m
  drive(0, 500, true);
  a.frame(f, now);
  CHECK(f.trip.show == 0);
  // Long enough, ended by the phone (bye): shown, and gone after its time.
  drive(50, 60000);
  a.message(parsed("{\"t\":\"bye\"}"), now);
  a.tick(now += 33);
  a.frame(f, now);
  CHECK(f.trip.show > 0 && f.trip.km > 0.8f);
  for (int i = 0; i < 400; i++) a.tick(now += 33);
  a.frame(f, now);
  CHECK(f.trip.show == 0);
  // Driving off hides it at once.
  drive(50, 60000);
  drive(0, 500, true);
  a.frame(f, now);
  CHECK(f.trip.show > 0);
  drive(20, 300);
  a.frame(f, now);
  CHECK(f.trip.show == 0);

  // The burn-in shift: never more than 2 px, moving over time, a pixel at a step.
  int lastX = 99, lastY = 99, moves = 0;
  bool small = true, smooth = true;
  for (int i = 0; i < 40; i++) {
    for (int k = 0; k < 30 * 30; k++) a.tick(now += 33);  // 30 s
    a.frame(f, now);
    small = small && std::abs(f.shiftX) <= 2 && std::abs(f.shiftY) <= 2;
    if (lastX != 99 && (f.shiftX != lastX || f.shiftY != lastY)) {
      moves++;
      if (std::abs(f.shiftX - lastX) > 2 || std::abs(f.shiftY - lastY) > 2) smooth = false;
    }
    lastX = f.shiftX;
    lastY = f.shiftY;
  }
  CHECK(small);
  CHECK(smooth);
  CHECK(moves >= 10);  // 20 minutes: a step every 90 s
}

void autoBrightness() {
  // cfg.auto (0.2.17): the car's dimming as a factor on the user's own brightness.
  Message m;
  const char* c = "{\"t\":\"cfg\",\"auto\":40}";
  CHECK(proto::parse(c, strlen(c), m) && m.type == MsgType::Config && m.autoBright == 40 && m.bright == -1);
  const char* low = "{\"t\":\"cfg\",\"auto\":0}";
  CHECK(proto::parse(low, strlen(low), m) && m.autoBright == 5);
  const char* none = "{\"t\":\"cfg\",\"bright\":60}";
  CHECK(proto::parse(none, strlen(none), m) && m.autoBright == -1 && m.bright == 60);

  TestPlatform p;
  p.token = "T1";
  p.bright = 80;
  App a(p, "4F2A");
  uint64_t now = 1000;
  a.begin(now);
  a.connected(now);
  a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":5}"), now);
  a.tick(now += 33);
  CHECK(p.panelBright == 80 && std::fabs(p.panelDim - 1.0f) < 0.01f);
  a.message(parsed(c), now);
  for (int i = 0; i < 200; i++) a.tick(now += 33);
  // Faded to 40 % of the user's brightness, which itself is untouched and not stored again.
  CHECK(p.panelBright == 80 && std::fabs(p.panelDim - 0.4f) < 0.01f);
  CHECK(a.brightness() == 80 && p.bright == 80);
  a.disconnected(now);
  for (int i = 0; i < 200; i++) a.tick(now += 33);
  CHECK(std::fabs(p.panelDim - 1.0f) < 0.01f);
}

void assist() {
  // v.ap (0.2.19): Autopilot or FSD steers.
  Message m;
  const char* fsd = "{\"t\":\"v\",\"now\":1000,\"kmh\":80,\"ap\":\"fsd\"}";
  const char* on = "{\"t\":\"v\",\"now\":1000,\"kmh\":80,\"ap\":\"on\"}";
  const char* off = "{\"t\":\"v\",\"now\":1000,\"kmh\":80}";
  const char* odd = "{\"t\":\"v\",\"now\":1000,\"kmh\":80,\"ap\":7}";
  CHECK(proto::parse(fsd, strlen(fsd), m) && m.assist == Assist::Fsd);
  CHECK(proto::parse(on, strlen(on), m) && m.assist == Assist::Autopilot);
  CHECK(proto::parse(off, strlen(off), m) && m.assist == Assist::None);
  CHECK(proto::parse(odd, strlen(odd), m) && m.assist == Assist::None);

  TestPlatform p;
  p.token = "T1";
  App a(p, "4F2A");
  uint64_t now = 1000;
  a.begin(now);
  a.connected(now);
  a.message(parsed("{\"t\":\"hello\",\"proto\":1,\"token\":\"T1\",\"now\":5}"), now);
  Frame f;
  const auto run = [&](const char* v, int ms) {
    for (const uint64_t end = now + ms; now < end;) {
      now += 33;
      if (v != nullptr) a.message(parsed(v), now);
      a.tick(now);
    }
    a.frame(f, now);
  };
  run(off, 5000);
  CHECK(f.screen == Screen::Drive && f.assist.mode == Assist::None);
  run(on, 500);
  CHECK(f.assist.mode == Assist::Autopilot && f.assist.age < 0.6f && f.assist.fsd < 0.01f && f.assist.out == 0);
  // Autopilot hands over to FSD: the colours ease over, the light does not start anew.
  run(fsd, 3000);
  CHECK(f.assist.mode == Assist::Fsd && f.assist.age > 3.0f && f.assist.fsd > 0.98f && f.assist.flow > 0);
  // The driver takes over: it goes out, then it is gone.
  run(off, 400);
  CHECK(f.assist.mode == Assist::Fsd && f.assist.out > 0.3f && f.assist.out < 1);
  run(off, 600);
  CHECK(f.assist.mode == Assist::None);
  // Engaged again while it goes out: from the start.
  run(fsd, 2000);
  run(off, 200);
  run(fsd, 200);
  CHECK(f.assist.mode == Assist::Fsd && f.assist.age < 0.3f && f.assist.out == 0);
  // No word from the phone: the display stops saying so with the link, and only a new `v` brings it back.
  run(nullptr, 3300);
  CHECK(f.linkLost && f.assist.mode == Assist::None);
  run(fsd, 100);
  CHECK(!f.linkLost && f.assist.mode == Assist::Fsd);
  a.message(parsed("{\"t\":\"bye\"}"), now);
  run(nullptr, 100);
  CHECK(f.assist.mode == Assist::None);
}

int runChecks() {
  framing();
  parsing();
  parsing02();
  bulkTransfers();
  timeSync();
  nav();
  mapGeometry();
  app();
  app02();
  launch();
  notices();
  tolerance();
  noLimit();
  tripAndShift();
  autoBrightness();
  assist();
  printf("Checks: %d passed, %d failed\n", g_passed, g_failed);
  return g_failed;
}
