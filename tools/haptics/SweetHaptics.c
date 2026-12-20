/*
 * SweetHaptics: an AudioServerPlugIn for gauguin's AW8624 vibration motor.
 *
 * Publishes an output device ("Actuator", mono Float32, 48 kHz) for
 * mediaserverd's VirtualAudioDevice_Actuator, and streams what iOS plays
 * into it to /dev/vibpcm (signed 8-bit, 24 kHz: averaged 2:1 and scaled);
 * and a "Speaker" device (stereo) whose samples go to audiod (tools/audio).
 *
 * Spike build: every property query the host makes, and every call into the
 * plug-in, is logged once through "log ..." writes to /dev/vib, which the
 * kernel prints as "VIBLOG:" console lines. That shows what VirtualAudio
 * looks for in an actuator device. See docs/HAPTICS-design.md.
 *
 * Written against the public AudioServerPlugIn.h interface.
 */
#include <TargetConditionals.h>
#include <os/availability.h>
/* The plug-in API is marked macOS-only in the headers, but iOS's HAL uses it too. */
#undef API_UNAVAILABLE
#define API_UNAVAILABLE(...)
#undef API_AVAILABLE
#define API_AVAILABLE(...)
#undef API_DEPRECATED
#define API_DEPRECATED(...)
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <math.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <limits.h>
#include <errno.h>

#define kPlugIn		kAudioObjectPlugInObject	/* 1 */
#define kDevice		2
#define kStream		3
#define kRate		48000.0
#define kZeroPeriod	4800u		/* frames between zero time stamps (100 ms) */
#define kDevName	"Actuator"
/*
 * Physical device UID. VirtualAudio.plugin's DeviceFactory picks the device
 * class by UID ("Actuator" -> Device_Actuator_Aspen) and builds the
 * VirtualAudioDevice_Actuator VAD that the haptic engine looks up on top of it.
 * A "VirtualAudioDevice_*" UID here is skipped as one of VirtualAudio's own.
 */
#define kDevUID		"Actuator"
#define kModelUID	"SweetHaptics"
/*
 * Second device: the speaker. VirtualAudio's DeviceFactory picks the device
 * class by physical UID, and "Speaker" is the built-in speaker's, so it builds
 * the default output VADs on it (an iPhone's haptic engine also needs a default
 * output: HapticSynth RunMode 3). What iOS plays is converted to stereo S16 and
 * written to audiod's FIFO (audiod serve, tools/audio), which plays it through
 * the audio DSP and the CS35L41 speaker amp. Without audiod the FIFO has no
 * reader and the samples are dropped.
 */
#define kSpk		4
#define kSpkStream	5
#define kSpkName	"Speaker"
#define kSpkUID		"Speaker"	/* default; spkuid=UID in kConfPath, read before publishing */
static CFStringRef gSpkUID;
#define kSpkFifo	"/var/tmp/sweetaudio.pcm"
/*
 * The speaker is published kSpkDelay seconds after Initialize (spkdelay=S in
 * kConfPath, 0 = at once). VirtualAudio admits it only once its serialization
 * context is ready, after it has built the default VAD on the null device, and
 * a port added during that start-up does not re-route; one that appears later,
 * like a hot-plugged USB device, should.
 */
#define kSpkDelay	10
static atomic_int gSpkPublished;
/*
 * Third device: "Hawking", the always-on ("Hey Siri") microphone. Every
 * default-output route to the speaker needs a route for VirtualAudio's
 * mandatory Hawking VAD (vhaw), whose only abstract route other than the null
 * device's is [ phki / pap ]: with no Hawking Input port, the route to pspk is
 * dropped and vdef stays on Null_Device. DeviceFactory makes
 * Device_Hawking_Aspen for UID "Hawking". One mono input stream that reads as
 * silence. Published with the speaker; hawking=0 in kConfPath leaves it out.
 */
#define kHaw		6
#define kHawStream	7
#define kHawName	"Hawking"
#define kHawUID		"Hawking"
static int gHawOn = 1;
#define kManufacturer	"Sweet"

static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint gRefs = 1;
static unsigned gIORunning[3];			/* [0] Actuator, [1] Speaker, [2] Hawking */
static uint64_t gAnchorHost[3], gNumberTimeStamps[3];
static unsigned long gSpkFrames, gSpkSent, gSpkDropped;
static int gSpkFd = -1;
static uint64_t gSpkRetry;
#define DIX(dev)	((dev) == kSpk ? 1 : (dev) == kHaw ? 2 : 0)
static double gTicksPerFrame;
static int gPCM = -1;
static float gCarry;
static int gHaveCarry;
static unsigned long gFramesOut, gDropped;

/*
 * Feel tuning, read from kConfPath (key=value lines) and re-read whenever the
 * file changes, so settings apply to the next tap without restarting
 * mediaserverd:
 *   gain=F      output scale, clipped at full scale (default 1.0)
 *   mode=pass   send iOS's waveform as is (default)
 *   mode=f0     keep iOS's envelope but replace the carrier with a sine at f0
 *               (the LRA's resonance), which an LRA turns into more force
 *   f0=HZ       carrier for mode=f0 (default 205, the AW8624 LRA)
 *   release=MS  envelope release for mode=f0 (default 8)
 *   capture=1   append non-silent input blocks (float32, 48 kHz) to kCapPath
 */
#define kConfPath	"/var/local/sweethaptics.conf"
#define kCapPath	"/var/tmp/sh-cap.f32"
#define kCapMax		(16u << 20)
static struct {
	float gain, f0, release;
	int f0mode, capture;
} gCfg = { 1.0f, 205.0f, 8.0f, 0, 0 };
static struct timespec gConfTime;
static unsigned long gConfCheck;
static float gEnv;
static double gPhase;
static int gCap = -1;
static unsigned long gCapBytes;

/* ---- logging through /dev/vib ("log TEXT" -> console "VIBLOG: TEXT") ---- */

static void
vlog(const char *fmt, ...)
{
	char b[190];
	int n = snprintf(b, sizeof(b), "log SH ");
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b + n, sizeof(b) - (size_t)n, fmt, ap);
	va_end(ap);
	int fd = open("/dev/vib", O_WRONLY);
	if (fd >= 0) {
		(void)write(fd, b, strlen(b));
		close(fd);
	}
}

static const char *
cc4(UInt32 v, char *o)
{
	for (int i = 0; i < 4; i++) {
		char c = (char)(v >> (24 - 8 * i));
		o[i] = (c >= 0x20 && c < 0x7f) ? c : '?';
	}
	o[4] = 0;
	return o;
}

/* Log each (object, selector, scope, call) once, up to 400 lines. */
static void
qlog(const char *what, AudioObjectID obj, const AudioObjectPropertyAddress *a, OSStatus r)
{
	static struct { AudioObjectID o; UInt32 s, sc; char w; } seen[400];
	static unsigned nseen;
	pthread_mutex_lock(&gLock);
	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].o == obj && seen[i].s == a->mSelector && seen[i].sc == a->mScope && seen[i].w == what[0]) {
			pthread_mutex_unlock(&gLock);
			return;
		}
	}
	if (nseen >= 400) {
		pthread_mutex_unlock(&gLock);
		return;
	}
	seen[nseen].o = obj;
	seen[nseen].s = a->mSelector;
	seen[nseen].sc = a->mScope;
	seen[nseen].w = what[0];
	nseen++;
	pthread_mutex_unlock(&gLock);
	char s1[5], s2[5];
	vlog("%s obj %u '%s' scope '%s' el %u -> %d", what, obj, cc4(a->mSelector, s1), cc4(a->mScope, s2),
	    a->mElement, (int)r);
}

/* ---- COM plumbing ---- */

static HRESULT SH_QueryInterface(void *, REFIID, LPVOID *);
static ULONG SH_AddRef(void *);
static ULONG SH_Release(void *);
static OSStatus SH_Initialize(AudioServerPlugInDriverRef, AudioServerPlugInHostRef);
static OSStatus SH_CreateDevice(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo *, AudioObjectID *);
static OSStatus SH_DestroyDevice(AudioServerPlugInDriverRef, AudioObjectID);
static OSStatus SH_AddDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
static OSStatus SH_RemoveDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
static OSStatus SH_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
static OSStatus SH_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
static Boolean SH_HasProperty(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *);
static OSStatus SH_IsPropertySettable(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, Boolean *);
static OSStatus SH_GetPropertyDataSize(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *);
static OSStatus SH_GetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32, UInt32 *, void *);
static OSStatus SH_SetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32, const void *);
static OSStatus SH_StartIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus SH_StopIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus SH_GetZeroTimeStamp(AudioServerPlugInDriverRef, AudioObjectID, UInt32, Float64 *, UInt64 *, UInt64 *);
static OSStatus SH_WillDoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, Boolean *, Boolean *);
static OSStatus SH_BeginIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *);
static OSStatus SH_DoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *, void *, void *);
static OSStatus SH_EndIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *);

static AudioServerPlugInDriverInterface gInterface = {
	NULL,
	SH_QueryInterface, SH_AddRef, SH_Release,
	SH_Initialize, SH_CreateDevice, SH_DestroyDevice,
	SH_AddDeviceClient, SH_RemoveDeviceClient,
	SH_PerformDeviceConfigurationChange, SH_AbortDeviceConfigurationChange,
	SH_HasProperty, SH_IsPropertySettable, SH_GetPropertyDataSize, SH_GetPropertyData, SH_SetPropertyData,
	SH_StartIO, SH_StopIO, SH_GetZeroTimeStamp,
	SH_WillDoIOOperation, SH_BeginIOOperation, SH_DoIOOperation, SH_EndIOOperation,
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriver = &gInterfacePtr;

/* Factory named in Info.plist (CFPlugInFactories). */
__attribute__((visibility("default"))) void *
SweetHaptics_Create(CFAllocatorRef alloc, CFUUIDRef type)
{
	(void)alloc;
	vlog("factory called");
	return CFEqual(type, kAudioServerPlugInTypeUUID) ? gDriver : NULL;
}

static HRESULT
SH_QueryInterface(void *drv, REFIID iid, LPVOID *out)
{
	CFUUIDRef u = CFUUIDCreateFromUUIDBytes(NULL, iid);
	HRESULT r = E_NOINTERFACE;
	if (out && (CFEqual(u, IUnknownUUID) || CFEqual(u, kAudioServerPlugInDriverInterfaceUUID))) {
		atomic_fetch_add(&gRefs, 1);
		*out = gDriver;
		r = S_OK;
	}
	CFRelease(u);
	(void)drv;
	return r;
}

static ULONG
SH_AddRef(void *drv)
{
	(void)drv;
	return atomic_fetch_add(&gRefs, 1) + 1;
}

static ULONG
SH_Release(void *drv)
{
	(void)drv;
	unsigned r = atomic_load(&gRefs);
	if (r > 0) {
		r = atomic_fetch_sub(&gRefs, 1) - 1;
	}
	return r;
}

/*
 * Self-check from inside mediaserverd, about 20 s after load (the haptic
 * server starts about 9 s after the HAL): is the HapticSynth AudioUnit
 * (aumu/hsyn/appl) visible and can it be opened here, and does the HAL find
 * devices by the UIDs the haptic code asks for. Results go to /dev/vib.
 */
typedef struct {
	OSType type, subtype, manufacturer;
	UInt32 flags, mask;
} SHCompDesc;

static void *
sh_publish(void *arg)
{
	(void)arg;
	int delay = kSpkDelay;
	FILE *f = fopen(kConfPath, "r");
	char line[128];
	while (f && fgets(line, sizeof line, f)) {
		if (!strncmp(line, "spkdelay=", 9)) {
			delay = atoi(line + 9);
		} else if (!strncmp(line, "hawking=", 8)) {
			gHawOn = atoi(line + 8) != 0;
		} else if (!strncmp(line, "spkuid=", 7) && !gSpkUID) {
			line[strcspn(line, "\r\n")] = 0;
			if (line[7]) {
				gSpkUID = CFStringCreateWithCString(NULL, line + 7, kCFStringEncodingUTF8);
			}
		}
	}
	if (f) {
		fclose(f);
	}
	if (!gSpkUID) {
		gSpkUID = CFSTR(kSpkUID);
	}
	if (delay > 0) {
		sleep((unsigned)delay);
	}
	atomic_store(&gSpkPublished, 1);
	AudioObjectPropertyAddress a[2] = {
		{ kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, 0 },
		{ kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, 0 },
	};
	OSStatus r = gHost ? gHost->PropertiesChanged(gHost, kPlugIn, 2, a) : -1;
	char ub[64] = "";
	CFStringGetCString(gSpkUID, ub, sizeof ub, kCFStringEncodingUTF8);
	vlog("speaker published after %d s, UID %s, Hawking %s (device list changed -> %d)", delay, ub,
	    gHawOn ? "on" : "off", (int)r);
	return NULL;
}

static void *
sh_diag(void *arg)
{
	(void)arg;
	sleep(20);
	void *at = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_NOW);
	void *(*find)(void *, const SHCompDesc *) = at ? (void *(*)(void *, const SHCompDesc *))dlsym(at, "AudioComponentFindNext") : NULL;
	OSStatus (*getdesc)(void *, SHCompDesc *) = at ? (OSStatus (*)(void *, SHCompDesc *))dlsym(at, "AudioComponentGetDescription") : NULL;
	OSStatus (*inew)(void *, void **) = at ? (OSStatus (*)(void *, void **))dlsym(at, "AudioComponentInstanceNew") : NULL;
	OSStatus (*idisp)(void *) = at ? (OSStatus (*)(void *))dlsym(at, "AudioComponentInstanceDispose") : NULL;
	if (!find || !getdesc || !inew || !idisp) {
		vlog("diag: AudioToolbox symbols missing");
	} else {
		SHCompDesc d = { 'aumu', 'hsyn', 'appl', 0, 0 };
		void *c = find(NULL, &d);
		if (!c) {
			vlog("diag: HapticSynth aumu/hsyn/appl NOT visible in mediaserverd");
		} else {
			SHCompDesc g;
			getdesc(c, &g);
			void *inst = NULL;
			OSStatus e = inew(c, &inst);
			vlog("diag: HapticSynth visible (flags 0x%x), InstanceNew -> %d", (unsigned)g.flags, (int)e);
			if (inst) {
				idisp(inst);
			}
		}
	}
	OSStatus (*gd)(AudioObjectID, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *, void *) =
	    (OSStatus (*)(AudioObjectID, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *, void *))dlsym(RTLD_DEFAULT, "AudioObjectGetPropertyData");
	OSStatus (*gs)(AudioObjectID, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *) =
	    (OSStatus (*)(AudioObjectID, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *))dlsym(RTLD_DEFAULT, "AudioObjectGetPropertyDataSize");
	const AudioObjectPropertySelector lists[] = { 'dev#', 'rdv#' };
	for (int li = 0; gd && gs && li < 2; li++) {
		AudioObjectPropertyAddress da = { lists[li], 'glob', 0 };
		UInt32 sz = 0;
		OSStatus e = gs(1, &da, 0, NULL, &sz);
		AudioObjectID devs[32];
		UInt32 n = 0;
		if (!e && sz) {
			if (sz > sizeof devs) {
				sz = sizeof devs;
			}
			e = gd(1, &da, 0, NULL, &sz, devs);
			n = e ? 0 : sz / sizeof(AudioObjectID);
		}
		vlog("diag: HAL %s -> err %d, %u devices", li ? "rdv#" : "dev#", (int)e, (unsigned)n);
		for (UInt32 i = 0; i < n; i++) {
			AudioObjectPropertyAddress ua = { 'uid ', 'glob', 0 };
			CFStringRef u = NULL;
			char buf[96] = "?";
			UInt32 usz = sizeof u;
			if (gd(devs[i], &ua, 0, NULL, &usz, &u) == 0 && u) {
				CFStringGetCString(u, buf, sizeof buf, kCFStringEncodingUTF8);
				CFRelease(u);
			}
			vlog("diag:   device %u uid %s", (unsigned)devs[i], buf);
		}
	}
	const char *uids[] = { "VirtualAudioDevice_Actuator", "VirtualAudioDevice_Default" };
	for (int i = 0; gd && i < 2; i++) {
		CFStringRef u = CFStringCreateWithCString(NULL, uids[i], kCFStringEncodingUTF8);
		AudioObjectID dev = 0;
		struct {
			const void *in;
			UInt32 insz;
			void *out;
			UInt32 outsz;
		} tr = { &u, sizeof u, &dev, sizeof dev };
		AudioObjectPropertyAddress a = { 'duid', 'glob', 0 };
		UInt32 sz = sizeof tr;
		OSStatus e = gd(1, &a, 0, NULL, &sz, &tr);
		UInt32 alive = 0;
		if (!e && dev) {
			AudioObjectPropertyAddress la = { 'livn', 'glob', 0 };
			sz = sizeof alive;
			gd(dev, &la, 0, NULL, &sz, &alive);
		}
		vlog("diag: HAL duid %s -> err %d dev %u alive %u", uids[i], (int)e, (unsigned)dev, (unsigned)alive);
		CFRelease(u);
	}
	if (!gd) {
		vlog("diag: AudioObjectGetPropertyData not found");
	}
	return NULL;
}

static OSStatus
SH_Initialize(AudioServerPlugInDriverRef drv, AudioServerPlugInHostRef host)
{
	(void)drv;
	gHost = host;
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	gTicksPerFrame = (1e9 * tb.denom / tb.numer) / kRate;
	vlog("Initialize (pid %d, uid %d), ticks/frame %.3f", getpid(), getuid(), gTicksPerFrame);
	pthread_t t;
	if (pthread_create(&t, NULL, sh_diag, NULL) == 0) {
		pthread_detach(t);
	}
	if (pthread_create(&t, NULL, sh_publish, NULL) == 0) {
		pthread_detach(t);
	}
	return 0;
}

static OSStatus
SH_CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *c, AudioObjectID *o)
{
	(void)d; (void)desc; (void)c; (void)o;
	vlog("CreateDevice");
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus
SH_DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID dev)
{
	(void)d; (void)dev;
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus
SH_AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID dev, const AudioServerPlugInClientInfo *c)
{
	(void)d;
	vlog("AddDeviceClient dev %u client %u pid %d", dev, c ? c->mClientID : 0, c ? c->mProcessID : 0);
	return 0;
}

static OSStatus
SH_RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID dev, const AudioServerPlugInClientInfo *c)
{
	(void)d; (void)dev; (void)c;
	return 0;
}

static OSStatus
SH_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt64 a, void *i)
{
	(void)d; (void)dev; (void)a; (void)i;
	return 0;
}

static OSStatus
SH_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt64 a, void *i)
{
	(void)d; (void)dev; (void)a; (void)i;
	return 0;
}

/* ---- properties ---- */

static AudioStreamBasicDescription
sh_format(UInt32 ch)
{
	AudioStreamBasicDescription f = {0};
	f.mSampleRate = kRate;
	f.mFormatID = kAudioFormatLinearPCM;
	f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagsNativeEndian;
	f.mBytesPerPacket = 4 * ch;
	f.mFramesPerPacket = 1;
	f.mBytesPerFrame = 4 * ch;
	f.mChannelsPerFrame = ch;
	f.mBitsPerChannel = 32;
	return f;
}

/*
 * One table for size and data: returns kAudioHardwareUnknownPropertyError for
 * what this object does not have. out may be NULL (size only).
 */
static OSStatus
sh_prop(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata,
    UInt32 insize, UInt32 *outsize, void *out)
{
	union {
		UInt32 u;
		Float64 f;
		CFStringRef s;
		AudioObjectID ids[2];
		AudioValueRange range;
		AudioStreamBasicDescription asbd;
		AudioStreamRangedDescription ranged;
		UInt32 chans[2];
	} v;
	UInt32 n = 0;
	CFStringRef str = NULL;
	memset(&v, 0, sizeof(v));
	switch (obj) {
	case kPlugIn:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: v.u = kAudioObjectClassID; n = 4; break;
		case kAudioObjectPropertyClass: v.u = kAudioPlugInClassID; n = 4; break;
		case kAudioObjectPropertyOwner: v.u = kAudioObjectUnknown; n = 4; break;
		case kAudioObjectPropertyManufacturer: str = CFSTR(kManufacturer); break;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList:
			v.ids[0] = kDevice; v.ids[1] = kSpk; v.ids[2] = kHaw;
			n = atomic_load(&gSpkPublished) ? (gHawOn ? 12 : 8) : 4;
			break;
		case kAudioPlugInPropertyBoxList: n = 0; if (outsize) { *outsize = 0; } return 0;
		case kAudioPlugInPropertyResourceBundle: str = CFSTR(""); break;
		case kAudioPlugInPropertyTranslateUIDToDevice: {
			CFStringRef uid = (qsize == sizeof(CFStringRef) && qdata) ? *(const CFStringRef *)qdata : NULL;
			v.u = kAudioObjectUnknown;
			if (uid && CFStringCompare(uid, CFSTR(kDevUID), 0) == kCFCompareEqualTo) {
				v.u = kDevice;
			} else if (uid && atomic_load(&gSpkPublished) && gSpkUID && CFStringCompare(uid, gSpkUID, 0) == kCFCompareEqualTo) {
				v.u = kSpk;
			} else if (uid && atomic_load(&gSpkPublished) && gHawOn && CFStringCompare(uid, CFSTR(kHawUID), 0) == kCFCompareEqualTo) {
				v.u = kHaw;
			}
			n = 4;
			break;
		}
		default: return kAudioHardwareUnknownPropertyError;
		}
		break;
	case kDevice:
	case kSpk:
	case kHaw: {
		int spk = obj == kSpk, haw = obj == kHaw;
		AudioObjectID stm = spk ? kSpkStream : haw ? kHawStream : kStream;
		/* the stream's scope: input for Hawking, output for the others */
		AudioObjectPropertyScope other = haw ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput;
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: v.u = kAudioObjectClassID; n = 4; break;
		case kAudioObjectPropertyClass: v.u = kAudioDeviceClassID; n = 4; break;
		case kAudioObjectPropertyOwner: v.u = kPlugIn; n = 4; break;
		case kAudioObjectPropertyName: str = spk ? CFSTR(kSpkName) : haw ? CFSTR(kHawName) : CFSTR(kDevName); break;
		case kAudioObjectPropertyManufacturer: str = CFSTR(kManufacturer); break;
		case kAudioObjectPropertyOwnedObjects:
			if (a->mScope == other) { n = 0; if (outsize) { *outsize = 0; } return 0; }
			v.ids[0] = stm; n = 4; break;
		case kAudioDevicePropertyStreams:
			if (a->mScope == other) { if (outsize) { *outsize = 0; } return 0; }
			v.ids[0] = stm; n = 4; break;
		case kAudioObjectPropertyControlList: if (outsize) { *outsize = 0; } return 0;
		case kAudioDevicePropertyDeviceUID: str = spk ? (gSpkUID ? gSpkUID : CFSTR(kSpkUID)) : haw ? CFSTR(kHawUID) : CFSTR(kDevUID); break;
		case kAudioDevicePropertyModelUID: str = CFSTR(kModelUID); break;
		case kAudioDevicePropertyTransportType: v.u = kAudioDeviceTransportTypeBuiltIn; n = 4; break;
		case kAudioDevicePropertyRelatedDevices: v.ids[0] = obj; n = 4; break;
		case kAudioDevicePropertyClockDomain: v.u = 0; n = 4; break;
		case kAudioDevicePropertyDeviceIsAlive: v.u = 1; n = 4; break;
		case kAudioDevicePropertyDeviceIsRunning: v.u = gIORunning[DIX(obj)] > 0; n = 4; break;
		case kAudioDevicePropertyDeviceCanBeDefaultDevice: v.u = spk; n = 4; break;
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: v.u = spk; n = 4; break;
		case kAudioDevicePropertyLatency: v.u = 0; n = 4; break;
		case kAudioDevicePropertySafetyOffset: v.u = 0; n = 4; break;
		case kAudioDevicePropertyNominalSampleRate: v.f = kRate; n = 8; break;
		case kAudioDevicePropertyAvailableNominalSampleRates:
			v.range.mMinimum = v.range.mMaximum = kRate; n = sizeof(AudioValueRange); break;
		case kAudioDevicePropertyIsHidden: v.u = 0; n = 4; break;
		case kAudioDevicePropertyZeroTimeStampPeriod: v.u = kZeroPeriod; n = 4; break;
		case kAudioDevicePropertyPreferredChannelsForStereo: v.chans[0] = 1; v.chans[1] = spk ? 2 : 1; n = 8; break;
		default: return kAudioHardwareUnknownPropertyError;
		}
		break;
	}
	case kStream:
	case kSpkStream:
	case kHawStream: {
		int spk = obj == kSpkStream, haw = obj == kHawStream;
		UInt32 ch = spk ? 2 : 1;
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: v.u = kAudioObjectClassID; n = 4; break;
		case kAudioObjectPropertyClass: v.u = kAudioStreamClassID; n = 4; break;
		case kAudioObjectPropertyOwner: v.u = spk ? kSpk : haw ? kHaw : kDevice; n = 4; break;
		case kAudioObjectPropertyOwnedObjects: if (outsize) { *outsize = 0; } return 0;
		case kAudioObjectPropertyName: str = spk ? CFSTR(kSpkName) : haw ? CFSTR(kHawName) : CFSTR(kDevName); break;
		case kAudioStreamPropertyIsActive: v.u = 1; n = 4; break;
		case kAudioStreamPropertyDirection: v.u = haw; n = 4; break;	/* 0 = output, 1 = input */
		case kAudioStreamPropertyTerminalType:
			v.u = haw ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker; n = 4; break;
		case kAudioStreamPropertyStartingChannel: v.u = 1; n = 4; break;
		case kAudioStreamPropertyLatency: v.u = 0; n = 4; break;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat: v.asbd = sh_format(ch); n = sizeof(v.asbd); break;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats:
			v.ranged.mFormat = sh_format(ch);
			v.ranged.mSampleRateRange.mMinimum = v.ranged.mSampleRateRange.mMaximum = kRate;
			n = sizeof(v.ranged);
			break;
		default: return kAudioHardwareUnknownPropertyError;
		}
		break;
	}
	default:
		return kAudioHardwareBadObjectError;
	}
	if (str) {
		n = sizeof(CFStringRef);
	}
	if (outsize && !out) {
		*outsize = n;
		return 0;
	}
	if (out) {
		if (insize < n) {
			return kAudioHardwareBadPropertySizeError;
		}
		if (str) {
			CFRetain(str);
			*(CFStringRef *)out = str;
		} else {
			memcpy(out, &v, n);
		}
		if (outsize) {
			*outsize = n;
		}
	}
	return 0;
}

static Boolean
SH_HasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a)
{
	(void)d; (void)pid;
	UInt32 sz = 0;
	OSStatus r = sh_prop(obj, a, 0, NULL, 0, &sz, NULL);
	qlog("has", obj, a, r);
	return r == 0;
}

static OSStatus
SH_IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *out)
{
	(void)d; (void)pid;
	UInt32 sz = 0;
	OSStatus r = sh_prop(obj, a, 0, NULL, 0, &sz, NULL);
	if (out) {
		*out = false;
	}
	return r;
}

static OSStatus
SH_GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
    UInt32 qs, const void *qd, UInt32 *out)
{
	(void)d; (void)pid;
	OSStatus r = sh_prop(obj, a, qs, qd, 0, out, NULL);
	qlog("size", obj, a, r);
	return r;
}

static OSStatus
SH_GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
    UInt32 qs, const void *qd, UInt32 insize, UInt32 *outsize, void *out)
{
	(void)d; (void)pid;
	OSStatus r = sh_prop(obj, a, qs, qd, insize, outsize, out);
	qlog("get", obj, a, r);
	return r;
}

static OSStatus
SH_SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
    UInt32 qs, const void *qd, UInt32 insize, const void *in)
{
	(void)d; (void)pid; (void)qs; (void)qd; (void)insize; (void)in;
	qlog("set", obj, a, kAudioHardwareUnsupportedOperationError);
	return kAudioHardwareUnsupportedOperationError;
}

/* ---- IO ---- */

static OSStatus
SH_StartIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client)
{
	(void)d;
	int x = DIX(dev);
	pthread_mutex_lock(&gLock);
	if (gIORunning[x]++ == 0) {
		gAnchorHost[x] = mach_absolute_time();
		gNumberTimeStamps[x] = 0;
		if (!x) {
			gHaveCarry = 0;
			if (gPCM < 0) {
				gPCM = open("/dev/vibpcm", O_WRONLY | O_NONBLOCK);
			}
		}
	}
	unsigned running = gIORunning[x];
	int fd = gPCM;
	pthread_mutex_unlock(&gLock);
	vlog("StartIO dev %u client %u (running %u), /dev/vibpcm fd %d", dev, client, running, fd);
	return 0;
}

static OSStatus
SH_StopIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client)
{
	(void)d;
	int x = DIX(dev);
	pthread_mutex_lock(&gLock);
	if (gIORunning[x] > 0) {
		gIORunning[x]--;
	}
	unsigned running = gIORunning[x];
	pthread_mutex_unlock(&gLock);
	if (x == 1) {
		vlog("StopIO dev %u client %u (running %u), speaker: %lu frames, %lu sent, %lu dropped (fd %d)", dev, client,
		    running, gSpkFrames, gSpkSent, gSpkDropped, gSpkFd);
	} else {
		vlog("StopIO dev %u client %u (running %u), %lu frames out, %lu dropped", dev, client, running, gFramesOut, gDropped);
	}
	return 0;
}

static OSStatus
SH_GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, Float64 *sample, UInt64 *host, UInt64 *seed)
{
	(void)d; (void)client;
	int x = DIX(dev);
	double ticksPerPeriod = gTicksPerFrame * kZeroPeriod;
	uint64_t now = mach_absolute_time();
	uint64_t next = gAnchorHost[x] + (uint64_t)((double)(gNumberTimeStamps[x] + 1) * ticksPerPeriod);
	if (next <= now) {
		gNumberTimeStamps[x]++;
	}
	*sample = (Float64)(gNumberTimeStamps[x] * kZeroPeriod);
	*host = gAnchorHost[x] + (uint64_t)((double)gNumberTimeStamps[x] * ticksPerPeriod);
	*seed = 1;
	return 0;
}

static OSStatus
SH_WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, Boolean *will, Boolean *inPlace)
{
	(void)d; (void)client;
	*will = dev == kHaw ? (op == kAudioServerPlugInIOOperationReadInput) : (op == kAudioServerPlugInIOOperationWriteMix);
	*inPlace = true;
	return 0;
}

static OSStatus
SH_BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, UInt32 frames,
    const AudioServerPlugInIOCycleInfo *info)
{
	(void)d; (void)dev; (void)client; (void)op; (void)frames; (void)info;
	return 0;
}

static void
sh_conf(void)
{
	struct stat st;
	if (stat(kConfPath, &st) != 0) {
		st.st_mtimespec.tv_sec = 0;
		st.st_mtimespec.tv_nsec = 0;
	}
	if (st.st_mtimespec.tv_sec == gConfTime.tv_sec && st.st_mtimespec.tv_nsec == gConfTime.tv_nsec) {
		return;
	}
	gConfTime = st.st_mtimespec;
	float gain = 1.0f, f0 = 205.0f, rel = 8.0f;
	int f0mode = 0, capture = 0;
	FILE *f = fopen(kConfPath, "r");
	char line[128];
	while (f && fgets(line, sizeof line, f)) {
		char *v = strchr(line, '=');
		if (!v) {
			continue;
		}
		*v++ = 0;
		if (!strcmp(line, "gain")) {
			gain = strtof(v, NULL);
		} else if (!strcmp(line, "f0")) {
			f0 = strtof(v, NULL);
		} else if (!strcmp(line, "release")) {
			rel = strtof(v, NULL);
		} else if (!strcmp(line, "mode")) {
			f0mode = !strncmp(v, "f0", 2);
		} else if (!strcmp(line, "capture")) {
			capture = atoi(v);
		}
	}
	if (f) {
		fclose(f);
	}
	gCfg.gain = (gain > 0.0f && gain <= 8.0f) ? gain : 1.0f;
	gCfg.f0 = (f0 >= 50.0f && f0 <= 500.0f) ? f0 : 205.0f;
	gCfg.release = (rel >= 1.0f && rel <= 100.0f) ? rel : 8.0f;
	gCfg.f0mode = f0mode;
	if (capture && gCap < 0) {
		gCap = open(kCapPath, O_WRONLY | O_CREAT | O_APPEND, 0644);
		gCapBytes = 0;
	} else if (!capture && gCap >= 0) {
		close(gCap);
		gCap = -1;
	}
	gCfg.capture = capture;
	vlog("conf: gain %.2f mode %s f0 %.0f release %.0f ms capture %d (fd %d)", gCfg.gain,
	    gCfg.f0mode ? "f0" : "pass", gCfg.f0, gCfg.release, capture, gCap);
}

/*
 * Speaker WriteMix: stereo float [-1, 1] -> S16 -> audiod's FIFO, in writes of
 * at most PIPE_BUF bytes so each is taken whole or refused (never blocks the IO
 * thread). All-zero cycles are not sent: audiod pads gaps with silence and
 * stops the amp when nothing comes.
 */
static void
sh_speaker(const float *in, UInt32 frames)
{
	static int logged_open;
	if (gSpkFrames == 0) {
		vlog("first speaker WriteMix, %u frames", frames);
	}
	gSpkFrames += frames;
	if (gSpkFd < 0) {
		uint64_t now = mach_absolute_time();
		if (gSpkRetry && now < gSpkRetry) {
			gSpkDropped += frames;
			return;
		}
		gSpkFd = open(kSpkFifo, O_WRONLY | O_NONBLOCK);
		if (gSpkFd < 0) {
			int e = errno;
			if (logged_open < 5) {
				logged_open++;
				vlog("speaker: open %s: errno %d (%s)", kSpkFifo, e, e == ENXIO ? "no reader: audiod not serving" : strerror(e));
			}
			gSpkRetry = now + (uint64_t)(gTicksPerFrame * kRate);	/* again in 1 s */
			gSpkDropped += frames;
			return;
		}
		/* a write after audiod has gone must give EPIPE, not kill mediaserverd with SIGPIPE */
		int ns = fcntl(gSpkFd, F_SETNOSIGPIPE, 1);
		vlog("speaker: %s open (fd %d, nosigpipe %d)", kSpkFifo, gSpkFd, ns);
	}
	int any = 0;
	for (UInt32 i = 0; i < 2 * frames; i++) {
		if (in[i] != 0.0f) {
			any = 1;
			break;
		}
	}
	if (!any) {
		return;
	}
	int16_t buf[PIPE_BUF / 2];
	UInt32 done = 0;
	while (done < frames) {
		UInt32 n = frames - done;
		if (n > PIPE_BUF / 4) {
			n = PIPE_BUF / 4;
		}
		for (UInt32 i = 0; i < 2 * n; i++) {
			float x = in[2 * done + i] * 32767.0f;
			buf[i] = (int16_t)(x > 32767.0f ? 32767 : x < -32767.0f ? -32767 : lrintf(x));
		}
		ssize_t w = write(gSpkFd, buf, n * 4);
		if (w < 0 && errno == EPIPE) {
			vlog("speaker: audiod went away (EPIPE); reopening");
			close(gSpkFd);
			gSpkFd = -1;
			gSpkRetry = 0;
			logged_open = 0;
			gSpkDropped += frames - done;
			return;
		}
		if (w != (ssize_t)(n * 4)) {
			gSpkDropped += frames - done;	/* FIFO full: audiod behind */
			return;
		}
		gSpkSent += n;
		done += n;
	}
}

/* WriteMix: float [-1, 1] at 48 kHz -> int8 at 24 kHz (pairs averaged, tuned) -> /dev/vibpcm */
static OSStatus
SH_DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, AudioObjectID stream, UInt32 client, UInt32 op,
    UInt32 frames, const AudioServerPlugInIOCycleInfo *info, void *main, void *secondary)
{
	(void)d; (void)stream; (void)client; (void)info; (void)secondary;
	if (dev == kHaw) {
		if (op == kAudioServerPlugInIOOperationReadInput && main) {
			static int logged;
			if (!logged) {
				logged = 1;
				vlog("first Hawking ReadInput, %u frames (silence)", frames);
			}
			memset(main, 0, frames * sizeof(float));
		}
		return 0;
	}
	if (dev == kSpk) {
		if (op == kAudioServerPlugInIOOperationWriteMix && main) {
			sh_speaker(main, frames);
		}
		return 0;
	}
	if (op != kAudioServerPlugInIOOperationWriteMix || !main || gPCM < 0) {
		return 0;
	}
	static unsigned long calls;
	if (calls++ == 0) {
		vlog("first WriteMix, %u frames", frames);
	}
	if (gConfCheck == 0 || gFramesOut - gConfCheck >= 12000) {	/* every 250 ms */
		gConfCheck = gFramesOut + 1;
		sh_conf();
	}
	const float *in = main;
	if (gCap >= 0 && gCapBytes < kCapMax) {
		for (UInt32 i = 0; i < frames; i++) {
			if (in[i] != 0.0f) {
				ssize_t cw = write(gCap, in, frames * sizeof(float));
				gCapBytes += cw > 0 ? (unsigned long)cw : 0;
				break;
			}
		}
	}
	const float rel = expf(-1.0f / (gCfg.release * 0.001f * 48000.0f));
	const double dphi = 2.0 * M_PI * gCfg.f0 / 24000.0;
	int8_t outb[2048];
	unsigned n = 0, any = 0;
	for (UInt32 i = 0; i < frames && n < sizeof(outb); i++) {
		float x = in[i];
		float ax = fabsf(x);
		gEnv = ax > gEnv ? ax : gEnv * rel;
		if (!gHaveCarry) {
			gCarry = x;
			gHaveCarry = 1;
			continue;
		}
		float m;
		if (gCfg.f0mode) {
			m = gEnv < 1e-4f ? 0.0f : gEnv * (float)sin(gPhase) * gCfg.gain * 127.0f;
			gPhase += dphi;
			if (gPhase > 2.0 * M_PI) {
				gPhase -= 2.0 * M_PI;
			}
		} else {
			m = (gCarry + x) * 0.5f * gCfg.gain * 127.0f;
		}
		gHaveCarry = 0;
		if (m > 127.0f) {
			m = 127.0f;
		} else if (m < -127.0f) {
			m = -127.0f;
		}
		outb[n] = (int8_t)m;
		any |= (unsigned)(outb[n] != 0);
		n++;
	}
	gFramesOut += frames;
	if (!any) {
		return 0;	/* silence: let the motor stop */
	}
	ssize_t w = write(gPCM, outb, n);
	if (w < (ssize_t)n) {
		gDropped += n - (w > 0 ? (unsigned)w : 0u);
	}
	return 0;
}

static OSStatus
SH_EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, UInt32 frames,
    const AudioServerPlugInIOCycleInfo *info)
{
	(void)d; (void)dev; (void)client; (void)op; (void)frames; (void)info;
	return 0;
}
