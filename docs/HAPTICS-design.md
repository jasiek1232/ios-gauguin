# Haptics on gauguin: design

Goal: iOS vibration (ringtone patterns, system and keyboard haptics, Core Haptics) plays on the
Awinic AW8624 motor driver of the Mi 10T Lite.

## Where it stands (Dec 2026)

| Piece | State |
|---|---|
| AW8624 kernel driver (`bsd/dev/gauguin_haptic.c`, xnu 0118) | works: `/dev/vib` takes "buzz N ms" (CONT mode) |
| `/arm-io/vibrator` ADT node | done: MobileGestalt says "has vibrator" |
| `/product/haptics` `closed-loop` = 1, `supports-3rd-party-haptics` = 1 | done: Settings shows **Sounds & Haptics** |
| Haptic audio output | **missing**: a pattern tap does nothing |

## How iOS plays haptics (from the trace and the dyld cache)

1. Vibration patterns and Core Haptics are rendered by the vibe engine (HapticSynth AU) in
   mediaserverd into an audio stream of type `kMEStreamType_HapticOutput` (`AQHapticOutputNode`).
2. `AQHapticOutputNode` looks for the virtual audio device `VirtualAudioDevice_Actuator`, route
   `out-Actuator` ("AQMEIO_HAL for kVirtualAudioDeviceUID_Actuator not found!" when it is missing).
3. mediaserverd's VirtualAudio layer builds the `VirtualAudioDevice_*` devices on top of physical HAL
   devices. The HAL code knows a physical device named **"Actuator"** (next to "Speaker", "Codec",
   "Baseband Voice" and others in HALS_IOEngine2).
4. On the iPhone X that physical device is an I2S audio device: `/arm-io/mca5/mca5a/audio-haptic`,
   compatible `audio-data,actuator`, one data source "Actuator", 48 kHz.
5. Physical HAL devices come from kernel IOAudio2 drivers or from **AudioServerPlugIn** bundles in
   `/System/Library/Audio/Plug-Ins/HAL`. Each bundle is loaded only if its
   `AudioServerPlugIn_LoadingConditions` IOService match succeeds (AppleAOPAudioPlugin matches
   `AppleAOPAudioController`). That is the documented, public API (CoreAudio/AudioServerPlugIn.h).

So gauguin needs a physical HAL device that VirtualAudio accepts as "Actuator", with its samples sent
to the motor.

## Architecture

```
vibe engine / Core Haptics (mediaserverd)
        │  Float32 mono, 48 kHz (expected)
VirtualAudioDevice_Actuator   (built by iOS)
        │
SweetHaptics.driver           (new AudioServerPlugIn, runs inside mediaserverd)
        │  convert to signed 8-bit, resample 48 → 24 kHz, write()
/dev/vibpcm                   (new kernel node, xnu 0120)
        │  I2C 400 kHz, RTP FIFO
AW8624 → LRA motor
```

### Kernel: AW8624 RTP streaming (xnu 0120)

From the Xiaomi driver (MiCode gauguin-r-oss, aw8624.c):
- RTP mode: `SYSCTRL` play mode RTP (bit 2), samples are signed 8-bit written to `RTP_DATA` (0x06) in
  I2C burst writes.
- Sample rate set by `PWMDBG` (0x2e) bits 5–6: 48 kHz (0), 24 kHz (2), 12 kHz (3). Xiaomi uses 24 kHz.
  24 kB/s is about 55% of a 400 kHz I2C bus, so it fits.
- FIFO levels: almost-empty `FIFO_AEH/AEL` (0x23/0x24) = base_addr/2, almost-full `FIFO_AFH/AFL`
  (0x25/0x26) = base_addr × 3/4. Xiaomi takes base_addr from the RAM waveform file, which we don't
  load. **To check:** the FIFO size we can use without it (pick a base_addr, confirm on hardware).
- Refill on `SYSINT` FF_AEI (almost empty), stop on FF_AFI (almost full). Our driver polls instead of
  using the gpio53 interrupt: a kernel thread checks `SYSINT` every few ms while a stream runs.

New node `/dev/vibpcm`: `write()` takes raw signed 8-bit samples at 24 kHz into a kernel ring buffer
(about 250 ms), and the thread moves them into the FIFO. When the ring runs dry: brake, stop and
standby, as `aw_buzz` does now. `/dev/vib` (buzz N ms) stays for tests.

### User side: SweetHaptics.driver (AudioServerPlugIn)

- One plug-in object, one device, one output stream, mono Float32 at 48 kHz (with 24 kHz offered too,
  if VirtualAudio accepts it).
- Device name and UID "Actuator" (exact naming is the open question below). Transport type built-in.
- Loading condition: IOService match `IONameMatch` = `vibrator` (our ADT node).
- IO: on `WriteMix` it converts to int8, resamples 2:1 and calls `write()` on `/dev/vibpcm`. The
  timestamps come from a host-clock zero time stamp like any software device.
- Built by a new CI workflow, like `wland.yml`: iPhoneOS SDK clang, a `.driver` bundle, ad-hoc
  signed. SWEET AMFI treats ad-hoc code as platform code.
- Installed to `/System/Library/Audio/Plug-Ins/HAL/SweetHaptics.driver`. That changes the system
  volume, so it is done only with the user's OK, with an easy undo (delete the bundle).

## Open questions and risks

1. **How VirtualAudio picks the Actuator's physical device.** Is it the HAL device's name or UID
   "Actuator", a port or data source type, or a per-product config? Stage 1 answers this. If a plain
   "Actuator" device isn't picked up, the next step is reading VirtualAudio's selection code in the
   dyld cache.
2. **Library validation in mediaserverd.** Our ad-hoc dylibs haven't been loaded into an Apple
   process before. SWEET AMFI should allow it; stage 1 shows it.
3. **Sandbox.** mediaserverd's sandbox may deny opening `/dev/vibpcm`. Fallbacks: give the node a
   name the profile allows, or move the hardware access to a small daemon over a socket.
4. **Logging.** The plug-in can't easily write files from mediaserverd. Plan: a text command
   `log <msg>` on `/dev/vib` that the kernel prints to the console we already capture.
5. **Strength and tuning.** iOS patterns are designed for Apple's Taptic Engine, so they may feel weak
   or buzzy on this LRA (f0 205 Hz). Gain and the RTP rate are the knobs.

## Stages (one test boot each)

1. **Spike (no hardware):** a plug-in that loads, publishes an "Actuator" device and logs through
   `/dev/vib`. A small `haltest` tool lists the HAL devices, including any `VirtualAudioDevice_*`.
   Answers questions 1–4.
2. **Kernel RTP (xnu 0120):** `/dev/vibpcm`, tested from SSH with a generated buzz (a 205 Hz sine
   burst).
3. **Connect:** the plug-in writes to `/dev/vibpcm`. Test with Ringtone → Haptics patterns, then
   keyboard and system haptics.
4. **Finish:** gain and power (standby when idle); `sweetvib=1` and the haptics ADT become the default.

Stage 1 and stage 2 are independent; doing both before one test boot fits the batched-boot habit.

## Results: rtp120 boot (kernel 0120, SweetHaptics spike installed)

- **Kernel RTP works.** `echo "sine 400" > /dev/vib`: 9,600 samples in 451 ms, no refill gaps; `sine 1500`:
  36,000 samples in 1,549 ms. The user felt both, and the CONT buzz (`500`) still works.
- **The plug-in loads in mediaserverd** (uid 501) via `IONameMatch vibrator`: ad-hoc code is accepted
  (question 2), and its `/dev/vib` log writes arrive, so the sandbox allows that node (question 3, for
  /dev/vib; /dev/vibpcm is not tried until StartIO).
- **mediaserverd reads the device** once: class, UID, streams, formats ('pfta', 'pft '), rate, ring
  buffer size, safety offset, latency, transport, hidden, terminal type, starting channel, default
  device flags, and asks for 'cust', 'clok', 'cstb', 'accs', 'auto' and plug-in 'clk#' (not implemented).
- **No AddDeviceClient or StartIO**, and a Ringtone → Haptics tap calls nothing: VirtualAudio does not
  build `VirtualAudioDevice_Actuator` on this device (question 1 still open).
- Where the binding happens: the HAL's physical-device plug-in layer (`HALS_PDPlugIn`, "PhysicalDevicePlugIn_*",
  `Host_PhysicalDevicesCreated`, `LoadPlugIns`) in CoreAudio (dyld subcache .13). VirtualAudio sees the HAL's
  physical devices through it. The HAL's "Actuator" name list in HALS_IOEngine2 only names IO threads.
  `haltest list` sees no devices from a root shell (the HAL client loads plug-ins in-process there).
- Next: find which PD plug-in VirtualAudio is, where it is loaded from, and what makes a physical device
  its Actuator (likely a port/data-source object on the device rather than its name).

## Results: haptic server bring-up without a reboot (still on rtp120)

Tools added: `oslogdump` (reads the unified log on the phone through LoggingSupport's
`OSLogEventStore`; `-p PROCESS -g TEXT -s SECONDS`), `haltest au` (lists AudioUnit components),
`haltest mg KEY...` (MobileGestalt answers), `haltest-ent` (haltest with
`com.apple.coreaudio.register-internal-aus`), and a self-check thread in the plug-in that logs,
20 s after load and from inside mediaserverd, what the haptic code would find.

What the unified log and the dyld cache show:

1. A Ringtone → Haptics tap goes through Core Haptics to `AVHapticServer` in mediaserverd. That server
   never comes up: at every mediaserverd start, `HapticServerManager: Initialize` →
   `ServerManager: Failed to allocate HapticSynth (exception)` → `AVHapticServer init: Caught exception
   '-1' -- server bailing out`, and each tap then times out (`AVHapticClient ... Code=-4810`).
2. **AudioToolbox looks the haptic device up by UID.** `AQHapticOutputNode` and `SynthOutput(haptic)`
   ask the HAL for `VirtualAudioDevice_Actuator` (`duid`, then 'livn'). The plug-in device now uses that
   UID (commit d69f89a), and inside mediaserverd `duid` resolves it (device 51, alive).
3. **The HapticSynth AudioUnit is fine.** `aumu/hsyn/appl` (`AUHapticSynth`, libEmbeddedSystemAUs,
   registered by AudioToolboxCore's `RegisterAudioUnits_Instruments`) carries the private flag 0x8000; a
   plain process cannot see it, `haltest-ent` and mediaserverd can, and `AudioComponentInstanceNew`
   returns 0 in both.
4. **The real throw:** `SynthOutput.cpp:53 about to throw -1: Failed to default output Node`. HapticSynth's
   RunMode comes from two MobileGestalt answers: A = `gqDnklGQnpv5ilgh5uHckw` (true here), B =
   `DeviceClassNumber` is 1 or 6 (1 here) or feature flag `CoreAudioServices/audio_only_haptic_server`.
   A and B → RunMode 3 (haptic and audio outputs); A only → 1 (haptic only); not A → 2 (audio only).
   On an iPhone the audio SynthOutput is always built, and it needs the **default output node**.
5. The default output node is AQME's "Default" IO (node kind 0), which comes from MediaExperience's
   virtual-audio endpoint manager. That manager waits 9 s on `vadInitializationCompleteSemaphore` and
   gives up ("No Audio Device Available. This is a serious error.") at every start. It is signalled
   from `vaemAudioDevicesChanged` once the HAL device list (`dev#`) contains a device and `duid`
   finds `VirtualAudioDevice_Default`.
6. A second plug-in device, `Speaker (silent)` with UID `VirtualAudioDevice_Default`, is installed:
   `duid` finds it (device 55, alive) but the error is unchanged, because **the HAL device list is
   empty** in every process (mediaserverd, `haltest list`). AudioServerPlugIn devices are "physical"
   devices on iOS (CoreAudio has `kAudioHardwarePropertyPhysicalDeviceForUID`); only the VirtualAudio
   layer's devices are listed. The VirtualAudio builder itself is not found yet: no `.pdev` on the phone
   or in the 20H392 root image, and no cache image with its strings so far (`HALS_PDPlugIn` loads
   `.pdev`/`.plugin` from `/Library/Audio/Plug-Ins/HAL`).

Phone state after this: `/System/Library/Audio/Plug-Ins/HAL/SweetHaptics.driver` is the two-device
build; earlier builds are in `/var/local/SweetHaptics.driver.v1` (UID "Actuator"),
`.v2` (UID VirtualAudioDevice_Actuator) and `.v3` (with the self-check, one device).
`/usr/local/bin/oslogdump`, `haltest`, `haltest-ent` added. mediaserverd was restarted several times.

Next: find what puts a device into the HAL's `dev#` list on iOS (the VirtualAudio layer, or a property
that marks a plug-in device as virtual), so the endpoint manager finds `VirtualAudioDevice_Default`.
Fallback if that stays closed: implement the VAD-side properties MediaExperience reads
(`kVirtualAudioDevicePropertyType` and the port properties) on the plug-in devices.

**Found the VirtualAudio layer (same day):** it is `/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin`
(CoreAudio's `HALS_PDPlugIn` loads `.plugin`/`.pdev` from there). On this root image it sits in
`/Library/Audio/Plug-Ins/HAL.disabled/`: `tools/sweet-root-tweaks.py` (`audio()`) moved it out during
the sweet bring-up, because mediaserverd crash-looped inside it (ApplyBeamFormerPreference, from
`vaemVADSerializationListener`) when no default VAD existed. Without it, no VADs exist, the HAL device
list is empty, the endpoint manager times out, and the haptic engine cannot get its default output.
The plugin builds VADs ("VAD_Actuator", "VirtualAudioDevice_Actuator", ...) from source/destination
physical devices and port types, with device classes `Device_Actuator_Aspen`, `Device_Codec_Aspen`,
`Device_AOP_Aspen` (and asserts such as "Found no speaker device"); how it recognises a physical
device as the actuator or the speaker is not worked out yet. Next step needs the user's OK: move it back
into `HAL/` (reversible over SSH) and read what it logs about the two plug-in devices.

**VirtualAudio re-enabled, haptic engine starts (same day, still no reboot).** With the user's OK,
`VirtualAudio.plugin` was moved back from `HAL.disabled/` to `/Library/Audio/Plug-Ins/HAL/` and
mediaserverd restarted. It did not crash-loop this time: the default VAD ('vdef') now exists (on the
HAL's Null_Device), so the endpoint manager stops waiting. What else was needed:

1. VirtualAudio's DeviceListener reads the HAL's `rdv#` list (the physical devices; `dev#` lists only
   VADs). Its DeviceFactory picks the device class by physical UID: "Codec", "Speaker", "Actuator",
   "Voice", "AOP Audio-1", ... A `VirtualAudioDevice_*` UID is skipped (that is a VAD UID).
2. So the plug-in's motor device now has UID `Actuator` (the speaker stand-in: `SweetHaptics_Silent`).
   VirtualAudio then adopts it: port type `pact`, DSP chain `d22_actuator_general`, and the
   `VirtualAudioDevice_Actuator` VAD ('vzzz') is built on it. The haptic engine looks up that VAD.
3. Before the rename, the 'vzzz' VAD sat on the null device at 44.1 kHz and HapticSynth threw -10868
   ("couldn't set bus format") for its haptic bus. With the actuator adopted the bus is 48 kHz and
   "Initializing Haptic 2.0 Engine" completes; XPC clients connect, and the plug-in sees StartIO and
   WriteMix on the actuator.

Side note: overwriting a signed binary in place (`cat > file`) left iOS using the old signature
(entitlements ignored); `rm` first, then copy, fixed it.

Phone state: `/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin` restored (as on stock iOS);
SweetHaptics with UIDs Actuator / SweetHaptics_Silent; previous build in
`/var/local/SweetHaptics.driver.v4`. `tools/sweet-root-tweaks.py` still disables VirtualAudio for
new root images; that should change for gauguin once haptics are confirmed.

**Confirmed: a Settings → Sounds → Ringtone → Haptics pattern buzzes the motor (user-tested, same
boot).** The full stock path works: CoreHaptics → AVHapticServer (mediaserverd) → HapticSynth →
'vzzz' VAD (VirtualAudio, `d22_actuator_general`) → SweetHaptics `Actuator` → `/dev/vibpcm` → AW8624.
For new root images: `sudo tools/sweet-root-tweaks.py --keep-virtualaudio MOUNTED_ROOT` (default
still disables it, for sweet). Left to do: gain/feel tuning, whether the silent speaker device is still
needed, the "Could not get CMSession" client error, and making sweetvib=1 plus the haptics ADT the
gauguin default.

## Feel tuning (started 2026-12-20, set aside)

The plug-in now reads `/var/local/sweethaptics.conf` (key=value, re-read when the file changes, no
mediaserverd restart): `gain=F`, `mode=pass|f0`, `f0=HZ` (default 205), `release=MS`, `capture=1`
(appends non-silent input to `/var/tmp/sh-cap.f32`, float32 48 kHz). Installed with
`gain=1 mode=pass capture=0`, i.e. same output as before; previous build in
`/var/local/SweetHaptics.driver.v5`.

User test (rtp120, three Ringtone patterns): they buzz but **feel the same; the patterns are hard
to tell apart.** The capture (13.7 s) shows why that is plausible:
- iOS drives near full scale (peak 1.0, RMS 0.47) with a carrier of about 143 Hz, not the LRA's 205 Hz.
- The patterns differ mainly by short gaps (50–100 ms) between full-level bursts.
- Those gaps are likely lost: the kernel ring holds about 250 ms, the plug-in only skips writes for
  whole silent blocks, and the chip brakes only when the ring runs dry, so the LRA keeps ringing
  through short gaps.

Ideas for later: write silence (zeros) instead of skipping, so gaps reach the chip in time; a much
smaller kernel ring; brake on each gap (or let the chip's own brake run); then try `mode=f0`.
