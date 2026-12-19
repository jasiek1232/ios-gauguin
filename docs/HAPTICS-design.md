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
