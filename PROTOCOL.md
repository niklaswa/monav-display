# Monav Display protocol (version 1)

How Monav on the iPhone talks to the round display in the car. The phone does all the work —
position, plugins, forecasts, navigation — and sends what is to be shown; the display draws it,
counts down on its own and keeps going through a short gap in the link.

Bluetooth LE only. The display is the peripheral and advertises; Monav is the central and keeps a
pending connection to the paired display, so iOS connects (and wakes Monav in the background)
as soon as the display powers up with the car.

## GATT

| | UUID | |
| --- | --- | --- |
| Service | `FCAA986B-5D31-472A-86AC-5426528CF28D` | advertised (complete list of 128-bit UUIDs) |
| `inbox` | `1359E742-830F-4294-BA43-4FE4F7A9E4A9` | phone → display: Write, Write Without Response |
| `outbox` | `260A8427-49CC-4B70-B611-AF0A5215D625` | display → phone: Notify |
| `info` | `6DE16D5B-8847-40EF-AE08-31A8A73E3C4A` | Read: `{"fw":"0.1.0","proto":1,"id":"4F2A","paired":true}` |
| `bulk` | `F1B9AD33-D140-459E-82B0-F9BF8E8C4466` | phone → display: Write Without Response — binary transfers (firmware 0.2.0+) |

Advertising data carries the flags and the service UUID; the scan response carries the name
`Monav Display 4F2A`. The four hex digits (`id`) are the last two bytes of the Bluetooth address:
the display shows them while waiting, the app shows them in the list of displays found.

Pairing with Monav is done in the protocol (`hello`, below), not by Bluetooth bonding: reflashing
the display must never leave a stale bond on the phone that only Settings › Bluetooth › Forget can
clear. The one exception is opt-in: the iPhone's notifications (`cfg.ntf`, firmware 0.2.11) need an
encrypted, bonded link, so only then does the display ask the iPhone to pair (see "The iPhone's
notifications" below).

## Framing

Every write and every notification is one chunk:

```
byte 0     bit 7  FIRST — the chunk starts a message
           bit 6  LAST  — the chunk ends a message
           bits 0-5  sequence number, +1 per chunk, wraps at 64
bytes 1…   payload
```

A message is the payloads from a FIRST chunk to a LAST chunk, concatenated: one UTF-8 JSON object,
at most 1024 bytes. A chunk is at most the ATT MTU minus 3 bytes (iOS negotiates 185 or more; the
display must not assume more than 20 until the MTU exchange is done). A FIRST chunk in the middle
of a message drops what was collected; so does a sequence gap. Unknown message types and unknown
keys are ignored on both sides — that is how the protocol grows without a new version.

## Time

The phone sends its clock with every `v` message (`now`, milliseconds since 1970). The display
keeps `offset = now − own clock` and moves it only towards larger values (a message's `now` is
older than its arrival by the latency, so the fastest message gives the largest offset and is
closest to the truth) with a slow drift back down, so a late message cannot shift the countdowns.
Every other time in the protocol is phone time in milliseconds since 1970.

## Phone → display

### `hello` — first message on every connection

```json
{"t":"hello","proto":1,"token":"9f0c…32 hex…","lang":"de","now":1761220000123}
```

- No token stored on the display (fresh, or reset): it stores this one and answers `welcome` with
  `"fresh":true`. That is the pairing.
- Same token: `welcome`.
- Another token: `denied`. The display says it belongs to another phone and how to reset it.

Until `welcome`, the display ignores every other message from this connection. `lang` is `de` or
`en` and picks the language of the display's own texts. Optional: `"tz":120`, the phone's offset
from UTC in minutes, for the display's clock (standby, arrival time); left out, the display assumes
German time (CET/CEST). `cfg` may carry it too when it changes.

### `v` — vehicle, 5–10 times a second while a drive runs

```json
{"t":"v","now":1761220000123,"kmh":87.4,"lim":100}
```

`kmh` is the speed (from the car when the phone has it, otherwise GPS). `lim` is the speed limit in
km/h, left out when none is known. `-1` means a road without any limit (an unrestricted Autobahn):
from 0.2.14 the display shows Zeichen 282 there and scales the ring 0–260; older firmware treats it
as no limit known. Any other negative value or one above 300 means the same as `-1` (apps before
0.2.14 sent 9223372036854775807, which older firmware showed as a garbage number).

From firmware 0.2.0 (the map) `v` also carries the car's place, already put on the road the phone
matched (the route or the OpenStreetMap way), and its course:

```json
{"t":"v","now":1761220000123,"kmh":48.2,"lim":50,"lat":51.214231,"lon":6.782815,"hdg":87.5}
```

`hdg` is degrees from north, clockwise. Fixes come about once a second and are repeated in between;
the display runs the car on along `hdg` with `kmh` between two of them and eases towards each new
one, so the map glides instead of stepping.

From 0.2.16 `v` carries `"p":true` while the car is in P (only when Monav has the car's own data;
left out otherwise). The display counts each trip itself (distance from `kmh`, time, average over
the time moving, top speed) and shows a summary for 12 s when the car goes into P or `bye` comes,
if the trip was at least 500 m. A tap or driving off takes it away. A new trip starts with the
first `v` over 3 km/h outside P.

From 0.2.19 `v` carries `ap` while the car steers itself: `"ap":"on"` for Autopilot, `"ap":"fsd"`
for FSD (only when Monav has the car's own data; left out while the driver steers). The rim of the
glass lights up with it, and a badge names it. When `ap` is gone from a `v`, the light runs back
down; when the link is lost, it goes out at once, because the display then no longer knows.

The display also shifts its whole picture by up to 2 px, a pixel every 90 s along a small loop
(on the phone's clock once known), so nothing stays lit in the same place on the AMOLED.

### `s` — scene, whenever it changes and at least every 2 s while a drive runs

```json
{
  "t": "s", "at": 1761220000123,
  "light": {"st": "red", "from": 1761219990000, "to": 1761220012000, "d": 220, "adv": 48, "turn": "left"},
  "cam": {"k": "fixed", "d": 340, "vmax": 50, "label": "Fester Blitzer"},
  "sec": {"vmax": 80, "avg": 76.5},
  "turn": {"k": "right", "d": 300, "road": "Herzogstraße", "exit": 2, "eta": 1761220900000}
}
```

Every part is optional; a part left out means there is nothing of that kind to show.

- `at`: the phone time the distances (`d`, metres) refer to — the time of the GPS fix they were
  measured at, not when the scene is sent (Monav from build 33; before, a figure up to a second old
  went out stamped "now" and jumped back up on the glass). With the speed from `v` the display
  can run them down between two scenes. From 0.2.16 a distance to the same target that comes in
  a little farther than the glass shows (< 40 m, and less than half of it) holds instead of
  jumping up; down it follows at once.
- `light`: the next traffic light on the way. `st` is `red`, `green`, `uncertain` (the forecast
  is not sure) or `unknown`; `from` is when the current phase began, `to` when it ends (left out:
  not within the forecast). `from` stays put across forecast refreshes while the phase runs (Monav
  from build 35; from 0.2.18 the display keeps the earlier `from` of the same light in the same
  state). The HUD shows the light's card about 15 s before it at the current speed, 120–300 m
  (0.2.18; 400 m before), and keeps it once shown until the light is passed. `adv` is the speed
  that catches the green phase, `0` when green cannot be reached (stop), left out when the current
  speed is right. `turn` (`left`, `right`,
  `straight`) is the lane the light is for, left out when it is for all.
- `cam`: the speed camera ahead. `k` is `fixed`, `mobile`, `redlight`, `section`, `distance` or
  `other`; `vmax` is left out when unknown; `label` is a ready-made text in the phone's language.
- `sec`: an average speed check being driven through (`avg` so far, km/h).
- `turn`: the next manoeuvre while navigating. `k` is `straight`, `slightLeft`, `left`,
  `sharpLeft`, `slightRight`, `right`, `sharpRight`, `uTurn`, `keepLeft`, `keepRight`,
  `roundabout` or `arrive`; `road` is the street after it (or "Richtung …"); `exit` is the exit to
  take at a roundabout; `eta` is the arrival at the destination.

### `cfg` — settings from the app, after `welcome` and when they change

```json
{"t":"cfg","bright":80}
```

`bright` 5–100 sets the brightness (the display's own swipe changes it too and reports back with
`status`). From 0.2.0: `"tilt":true` lays the map down in perspective, `false` keeps it flat.
From 0.2.3: `"rot":-25` turns the whole picture that many degrees clockwise on the glass (any
integer, wrapped into 0–359), for a display that hangs at an angle. It applies from the next frame,
touches are turned back with it, and the display stores the angle once it has stopped changing, so
the boot and waiting screens stand straight too. Monav sends it with every step of its slider.
From 0.2.6: `"lang":"en"` switches the display's own texts like `hello`'s `lang` does, without a new
connection (the app's display language setting).

From 0.2.7, the look (all optional, kept on the display):

```json
{"t":"cfg","theme":"chrono","name":"Niklas","eggs":true,"layout":"clock"}
```

- `theme`: the screens without a drive — `classic`, `aurora`, `orbit`, `retro`, `photo` (the picture
  sent with `img`; without one the display falls back to `classic`), `chrono`, `stopwatch`.
- `name`: greeted by name when the phone connects (at most 23 bytes; empty: no name). Every `welcome`
  that is not a fresh pairing and not a reconnect mid-drive shows a greeting for a few seconds in the
  theme's look; driving off ends it.
- `intro` (0.2.9): a jump to hyperspace before the greeting — stars stretch into streaks in a
  lavender tunnel, a white flash, the greeting comes out of it. Driving off ends it with the greeting.
  From 0.2.10 the display keeps it and plays it at power-up instead of the traffic light; the first
  connection within 20 s of that gets the greeting without a second jump.
- `eggs`: small surprises — seven quick taps on the glass while parked, 88 mph, 42 km/h held, a few
  dates and times. On by default.
- `launch` (0.2.8): time 0–100 km/h. The phone sends `true` only while the speed in `v` comes from the car
  (GPS alone is too coarse). Every start from standing is timed on the phone's clock (`now` in `v`),
  interpolated at 1 and 100 km/h; a run counts when the car stood still for a second and reached
  100 km/h within 30 s without slowing by more than 4 km/h. While one runs the time ticks on the
  glass, then the result stays a few seconds and the display sends `{"t":"run","ms":4312,"best":true}`
  (`best`: faster than any before, kept on the display).
- `layout`: picks the layout as a tap on the glass would, and the display reports it back with
  `status`. `clock` keeps a watch face on during the drive — the `stopwatch` theme's when that is the
  theme, the `chrono` one otherwise — with the speed and the limit in it and the next warning as a chip.

- `tol` (0.2.13): percent over a limit that still counts as fine, 0–50 (0: none, the default). The
  speed ring stays green up to the limit plus that much (rounded to whole km/h: 10 % of 50 is 55),
  turns amber up to 5 km/h beyond and red after that; the camera pulse and the average speed check
  use the same margin. Older firmware ignores it.

- `auto` (0.2.17): automatic brightness, 5–100: percent of the display's own brightness (`bright`,
  the swipe), 100 for none. Monav follows the car's display with it (dimmer at night) and sends it
  whenever that changes. The display fades to it, does not store it and does not report it in
  `status`; it is back at 100 when the phone disconnects. `bright` and the swipe stay the user's own
  setting on top. Older firmware ignores it.

From 0.2.11, the iPhone's notifications (see "The iPhone's notifications" below):

```json
{"t":"cfg","ntf":"all","ntfText":false,"ntfFull":false}
```

- `ntf`: `off`, `calls` (incoming and missed calls) or `all`. Anything but `off` makes the display
  bond with the iPhone on this connection and subscribe to its notifications.
- `ntfText`: the message text too; without it the display shows the app and the sender (and a
  subtitle such as a group name) only.
- `ntfFull`: large while driving too. Without it a notification shows large (like the iPhone's
  StandBy) only when the car stands; while it moves, a small pill low on the glass keeps the speed
  visible. A ringing call is always large.

The display keeps all three.

### `chg` — charging stations, when the list changes (firmware 0.2.4)

```json
{"t":"chg","st":[[51.21423,6.78282,3],[51.21502,6.78011,0]]}
{"t":"chg","st":[[51.21423,6.78282,3,6]]}
```

Stations a charger plug-in reports live, nearest first, at most 16 within a few kilometres:
`[lat, lon, free]`, or `[lat, lon, free, total]` when the user wants the total too. The map layout
draws each as a pin with a bolt and the number — green while one is free, grey when full. An empty
list takes them off; `bye` drops them. Monav sends the list again after every connection.

### `bat` — the car is charging (firmware 0.2.8)

```json
{"t":"bat","soc":64.5,"kw":142,"km":326}
{"t":"bat","on":false}
```

Every few seconds while the car charges (`soc` percent, `kw` charging power, `km` range — each
optional but `soc`): the display shows its charging screen, the ring filling up to `soc` with the
percentage counting along. It ends with `"on":false`, after 15 s without `bat`, or when the car
moves (it wins over a drive standing at 0 km/h).

### `bye` — the drive ends or Monav quits

```json
{"t":"bye"}
```

The display shows its standby screen and dims.

## Display → phone

```json
{"t":"welcome","fw":"0.1.0","proto":1,"id":"4F2A","fresh":true,"bright":80,"layout":"hud"}
{"t":"denied","id":"4F2A"}
{"t":"status","bright":60}
{"t":"status","layout":"map"}
```

```json
{"t":"ntf","st":"pairing"}
{"t":"icon?","app":"net.whatsapp.WhatsApp"}
```

`ntf` (0.2.11) is how the link to the iPhone's notifications stands: `pairing` (the iPhone shows its
pairing request), `on`, `blocked` (the iPhone does not share its notifications with the display:
the service is missing or subscribing is refused; the display tries again every few seconds),
`denied` (pairing refused), `stale` (the iPhone holds keys the display no longer has — forget the
display in Settings › Bluetooth), `off`. `icon?` (0.2.11) asks for an app's icon, once per app and
connection; see `icon` below.

`layout` (0.2.0) is what a tap on the glass picked: `hud`, `focus`, `map`, (0.2.7) `clock` or
(0.2.15) `light` — the HUD, but a light within 400 m (600 m until 0.2.17) takes over the whole glass (what to do as the
headline, the speed that catches green or the seconds to the change big, the phase as the ring;
the HUD comes back while a camera alert pulses). Taps cycle hud → light → focus → map → clock. In
`welcome` and whenever it changes — the phone renders and sends map images only while it is `map`.
`img` (0.2.7, in `welcome`): a picture for the photo theme is stored. `run` (0.2.8): a timed
0–100 km/h, see `cfg.launch`.

## Pairing reset on the display

Holding a finger on the glass for three seconds asks whether to forget the paired phone; a tap
confirms. Holding the BOOT button for three seconds does the same without asking. The display then
accepts the next `hello` as a new pairing; if a phone is connected at that moment, the display
drops the connection, so the phone connects again and its `hello` pairs it (`"fresh":true`).

## Binary transfers (firmware 0.2.0)

Firmware images, map images and the route are too big for JSON. Each goes as one transfer: a JSON
message on `inbox` announces it with an id (1–255, the phone counts up and wraps), then the bytes
follow on `bulk`, each write

```
byte 0       transfer id
bytes 1–4    offset of the first data byte, little endian
bytes 5…     data (up to MTU − 3 − 5 bytes)
```

Flow control is the display's acknowledgement, on `outbox`, every 16 KiB it has taken in (stored or
written to flash) and once more when the last byte is in:

```json
{"t":"bulk","id":7,"got":49152}
```

The phone keeps at most 32 KiB beyond the last `got` in flight. A write whose offset is not the
next expected one is dropped, and the display asks once per gap for the rest:

```json
{"t":"bulk","id":7,"from":32768}
```

The phone goes back to `from`. No acknowledgement for 3 s: the phone resends from the last `got`.
A new transfer of the same kind replaces one still running; bytes for an id the display does not
know (any more) are dropped.

### Firmware update (`ota`)

```json
{"t":"ota","op":"begin","id":7,"size":1360624,"sha256":"9f0c…64 hex…","version":"0.2.1"}
```

The display opens the other app partition and answers `{"t":"ota","st":"ready","id":7}` (or
`{"t":"ota","st":"error","id":7,"err":"…"}`); only then do the bytes follow. It shows an update
screen with the progress while they come. Once the last byte is acknowledged:

```json
{"t":"ota","op":"end","id":7}
```

The display checks the SHA-256 and the image, makes the new partition the boot partition, answers
`{"t":"ota","st":"done","id":7}` and restarts half a second later. The phone sees it connect again;
the `welcome` names the new version. `{"t":"ota","op":"abort","id":7}` (or a lost connection)
leaves the running firmware as it is.

The new firmware starts on probation (the bootloader's app rollback): it marks itself good once it
has drawn its first frame, advertises and has run for 15 s. If it crashes or hangs before that, the
next start goes back to the previous firmware — the phone then sees the old version in `welcome` and
reports the update as rolled back.

### Map image (`map`)

```json
{"t":"map","op":"begin","id":8,"size":81234,"w":1024,"h":1024,"lat":51.2142,"lon":6.7828,"mpp":1.2}
```

A baseline JPEG, north up, whose centre pixel is at `lat`/`lon`, `mpp` metres per pixel. From 0.2.5 an
optional `"attr":"© OpenStreetMap"` (at most 39 bytes) names whom the picture is credited to; the
display writes it under the map, "© Apple Maps" when it is left out. The display
decodes it into its second map buffer and switches over once decoded, answering
`{"t":"map","st":"ready","id":8}`. At most 1024 × 1024 pixels and 1 MiB; an image the display cannot
take or decode is answered with `{"t":"map","st":"error","id":8,"err":"…"}`. Positions convert with the same flat projection on both sides,
around the image centre: east = (lon − lon₀) · 111 320 · cos(lat₀), north = (lat − lat₀) · 110 540,
in metres. The phone picks `mpp` by speed (closer in town, further out on the motorway) and centres
the next image ahead of the car, before the car comes near the edge of the current one.

The display draws the map turned to the driving direction, the car low in the circle, the route on
top, and in the `map` layout the speed, the limit and the card over a darkened picture.

### Picture for the photo theme (`img`, firmware 0.2.7)

```json
{"t":"img","op":"begin","id":10,"size":64211,"w":466,"h":466}
{"t":"img","op":"clear"}
```

A baseline JPEG of exactly 466 × 466 pixels, at most 256 KiB. The display decodes it (darkened where
the clock and the texts go), keeps it in flash — it survives restarts and firmware updates — and
answers `{"t":"img","st":"ready","id":10}`, or `"error"` with `err`. `clear` deletes it and is
answered with `{"t":"img","st":"cleared","id":0}`.

### App icon (`icon`, firmware 0.2.11)

```json
{"t":"icon","op":"begin","id":11,"size":9214,"w":192,"h":192,"app":"net.whatsapp.WhatsApp"}
{"t":"icon","op":"missing","app":"com.example.internal"}
```

The answer to `icon?`: a baseline JPEG of exactly 192 × 192 pixels, at most 64 KiB, the square
artwork without rounded corners (the display rounds them). The display keeps the last dozen (in
flash since 0.2.16, so they outlast the car switching it off), answers `{"t":"icon","st":"ready","id":11}` (or `"error"` with `err`) and draws the icon
from then on. `missing`: there is none; the display keeps its own symbol (a rounded square in a
colour of the app's with its initial, a handset for calls). Monav looks icons up in the App Store by
bundle identifier and keeps them; its own icon it brings along. From 0.2.16 a new notification
whose icon was asked for waits until the icon is there, `missing` comes, or 2.5 s have passed —
so it does not appear with the initial and switch to the icon a moment later. Calls never wait.

### Route (`route`)

```json
{"t":"route","op":"begin","id":9,"size":1200,"lat":51.2142,"lon":6.7828}
{"t":"route","op":"clear"}
```

The bytes are pairs of int16 little endian — metres east, metres north of `lat`/`lon` — the
route's line from a little behind the car to some kilometres ahead, thinned to about 10 m. Sent with
each map image while navigating; `clear` when the guidance ends.

## The iPhone's notifications (firmware 0.2.11)

With `cfg.ntf` set and the connection welcomed, the display asks the iPhone to secure the link
(an SMP Security Request: LE Secure Connections, Just Works, bonding). The first time, iOS shows
its pairing request; after that the stored keys encrypt the link without asking. On the encrypted
link the display — still the peripheral, as a GATT client — finds Apple's Notification Center
Service (ANCS) in the iPhone's database and subscribes to its Data Source and Notification Source.
Subscribing makes iOS ask once whether to share system notifications with the display.

Every new notification arrives as its id; the display asks for the app's bundle id, the title,
subtitle, message and the action labels, and once per app for its display name. What was there
before it subscribed is ignored. The display shows it as described under `cfg.ntf`; a tap takes it
away (it stays on the iPhone). A ringing call shows two buttons: the right one answers it, the left
one declines it (ANCS positive and negative action). A call answered or ended on the iPhone
disappears from the glass.

The display keeps at most three bonds and drops the oldest; a pairing reset keeps them (the same
iPhone usually pairs again). Reflashing with the web installer erases them: iOS then still holds
keys for a display that has none and refuses to connect until the display is forgotten in
Settings › Bluetooth. Monav sees that refusal (`peerRemovedPairingInformation`) and says so.

ANCS: https://developer.apple.com/library/archive/documentation/CoreBluetooth/Reference/AppleNotificationCenterServiceSpecification/
