#include "core/strings.h"

namespace monav {
namespace {

struct Entry {
  const char* de;
  const char* en;
};

// Order must match enum class Str.
constexpr Entry kStrings[] = {
    /* Waiting          */ {"Warte auf Monav", "Waiting for Monav"},
    /* ReadyToPair      */ {"Bereit zum Koppeln", "Ready to pair"},
    /* PairHint         */ {"Monav › Display einrichten", "Monav › Set up display"},
    /* Paired           */ {"Gekoppelt", "Paired"},
    /* PairedSub        */ {"Monav ist verbunden", "Monav is connected"},
    /* Denied1          */ {"Gehört zu einem", "Belongs to"},
    /* Denied2          */ {"anderen iPhone", "another iPhone"},
    /* DeniedHint       */ {"3 s halten zum Zurücksetzen", "Hold 3 s to reset"},
    /* ResetQuestion    */ {"Kopplung zurücksetzen?", "Reset pairing?"},
    /* ResetConfirm     */ {"Tippen zum Bestätigen", "Tap to confirm"},
    /* ResetDone        */ {"Kopplung gelöscht", "Pairing removed"},
    /* Connected        */ {"Verbunden", "Connected"},
    /* ConnectedSub     */ {"Bereit für die Fahrt", "Ready to drive"},
    /* LinkLost         */ {"Verbindung unterbrochen", "Connection lost"},
    /* Bye              */ {"Bis bald", "See you soon"},
    /* Kmh              */ {"km/h", "km/h"},
    /* LightRed         */ {"Rot", "Red"},
    /* LightGreen       */ {"Grün", "Green"},
    /* LightUncertain   */ {"Unsicher", "Uncertain"},
    /* LightUnknown     */ {"Ampel", "Light"},
    /* UntilGreen       */ {"bis Grün", "until green"},
    /* UntilRed         */ {"bis Rot", "until red"},
    /* KeepSpeed        */ {"Tempo halten", "Keep speed"},
    /* Slower           */ {"Langsamer", "Slow down"},
    /* Faster           */ {"Schneller", "Speed up"},
    /* Coast            */ {"Ausrollen", "Coast"},
    /* Wait             */ {"Warten", "Wait"},
    /* PullAway         */ {"Anfahren", "Go"},
    /* KmhForGreen      */ {"km/h f\xc3\xbcr Gr\xc3\xbcn", "km/h for green"},
    /* NoForecast       */ {"Keine Prognose", "No forecast"},
    /* TripDone         */ {"Fahrt beendet", "Trip complete"},
    /* TripMinutes      */ {"Minuten", "minutes"},
    /* TripHours        */ {"Stunden", "hours"},
    /* TripAvg          */ {"Ø km/h", "avg km/h"},
    /* TripMax          */ {"max km/h", "max km/h"},
    /* Section          */ {"Streckenradar", "Section check"},
    /* CamFixed         */ {"Fester Blitzer", "Fixed camera"},
    /* CamMobile        */ {"Mobiler Blitzer", "Mobile camera"},
    /* CamRedLight      */ {"Rotlichtblitzer", "Red-light camera"},
    /* CamSection       */ {"Abschnittskontrolle", "Section control"},
    /* CamDistance      */ {"Abstandskontrolle", "Distance check"},
    /* CamOther         */ {"Blitzer", "Speed camera"},
    /* Destination      */ {"Ziel", "Destination"},
    /* Roundabout       */ {"Kreisverkehr", "Roundabout"},
    /* ExitFmt          */ {"%d. Ausfahrt", "Exit %d"},
    /* ArrivalFmt       */ {"Ankunft %s", "Arrival %s"},
    /* Brightness       */ {"Helligkeit", "Brightness"},
    /* MapLoading       */ {"Karte lädt …", "Loading map …"},
    /* Attribution      */ {"© Apple Karten", "© Apple Maps"},
    /* UpdateTitle      */ {"Update auf", "Updating to"},
    /* DoNotPowerOff    */ {"Nicht ausschalten", "Do not switch off"},
    /* Verifying        */ {"Wird geprüft …", "Verifying …"},
    /* Restarting       */ {"Neustart …", "Restarting …"},
    /* UpdateFailed     */ {"Update fehlgeschlagen", "Update failed"},
    /* KeepsRunning     */ {"Die bisherige Version läuft weiter", "The current version keeps running"},
    /* GoodMorning      */ {"Guten Morgen", "Good morning"},
    /* GoodDay          */ {"Hallo", "Hello"},
    /* GoodEvening      */ {"Guten Abend", "Good evening"},
    /* HaveAGoodDrive   */ {"Gute Fahrt", "Have a good drive"},
    /* Warp             */ {"Lichtgeschwindigkeit", "Light speed"},
    /* WarpSub          */ {"Bitte anschnallen", "Fasten your seatbelt"},
    /* Answer           */ {"Die Antwort auf alles", "The answer to everything"},
    /* TimeTravel       */ {"88 mph · Zeitsprung", "88 mph · time jump"},
    /* MakeAWish        */ {"Wünsch dir was", "Make a wish"},
    /* NewYear          */ {"Frohes neues Jahr!", "Happy New Year!"},
    /* Christmas        */ {"Frohe Weihnachten", "Merry Christmas"},
    /* Leet             */ {"Elite-Zeit", "Elite time"},
    /* ZeroToHundred    */ {"0–100 km/h", "0–100 km/h"},
    /* NewBest          */ {"Neue Bestzeit", "New best"},
    /* Charging         */ {"Lädt", "Charging"},
    /* IncomingCall     */ {"Anruf", "Call"},
    /* MissedCall       */ {"Verpasster Anruf", "Missed call"},
    /* Accept           */ {"Annehmen", "Accept"},
    /* Decline          */ {"Ablehnen", "Decline"},
    /* Notification     */ {"Mitteilung", "Notification"},
    /* NoticePair       */ {"Am iPhone „Koppeln“ tippen", "Tap “Pair” on the iPhone"},
    /* NoticesOn        */ {"iPhone-Mitteilungen an", "iPhone notifications on"},
    /* Autopilot        */ {"Autopilot", "Driver assist"},
    /* Fsd              */ {"FSD", "FSD"},
};

static_assert(sizeof(kStrings) / sizeof(kStrings[0]) == static_cast<size_t>(Str::Count),
              "string table out of sync with enum class Str");

}  // namespace

const char* tr(Lang lang, Str id) {
  const Entry& e = kStrings[static_cast<size_t>(id)];
  return lang == Lang::En ? e.en : e.de;
}

}  // namespace monav
