#pragma once

// Every text the display draws itself, German and English, in one table. `hello.lang` picks the
// language; camera labels and road names come ready-made from the phone.

#include "core/model.h"

namespace monav {

enum class Str : uint8_t {
  Waiting,
  ReadyToPair,
  PairHint,
  Paired,
  PairedSub,
  Denied1,
  Denied2,
  DeniedHint,
  ResetQuestion,
  ResetConfirm,
  ResetDone,
  Connected,
  ConnectedSub,
  LinkLost,
  Bye,
  Kmh,
  LightRed,
  LightGreen,
  LightUncertain,
  LightUnknown,
  UntilGreen,
  UntilRed,
  KeepSpeed,
  Slower,
  Faster,
  Coast,
  Wait,         // light layout, standing at red (0.2.15)
  PullAway,     // ... standing at green
  KmhForGreen,  // under the speed that catches green
  NoForecast,   // a light without a forecast
  TripDone,     // the trip summary (0.2.16)
  TripMinutes,
  TripHours,
  TripAvg,
  TripMax,
  Section,
  CamFixed,
  CamMobile,
  CamRedLight,
  CamSection,
  CamDistance,
  CamOther,
  Destination,
  Roundabout,
  ExitFmt,  // "%d" = exit number
  ArrivalFmt,  // "%s" = time
  Brightness,
  MapLoading,
  Attribution,
  UpdateTitle,
  DoNotPowerOff,
  Verifying,
  Restarting,
  UpdateFailed,
  KeepsRunning,
  // Welcome and the surprises (0.2.7)
  GoodMorning,
  GoodDay,
  GoodEvening,
  HaveAGoodDrive,
  Warp,
  WarpSub,
  Answer,
  TimeTravel,
  MakeAWish,
  NewYear,
  Christmas,
  Leet,
  ZeroToHundred,
  NewBest,
  Charging,
  // The iPhone's notifications (0.2.11)
  IncomingCall,
  MissedCall,
  Accept,
  Decline,
  Notification,
  NoticePair,
  NoticesOn,
  // Autopilot and FSD (0.2.19)
  Autopilot,
  Fsd,
  Count,
};

const char* tr(Lang lang, Str id);

}  // namespace monav
