/*
 * haltest: check the haptics path on gauguin.
 *   haltest list [SEL]         list the audio devices the HAL client sees (name, UID, transport, streams)
 *   haltest sine MS HZ  write a sine to /dev/vibpcm from user space (signed 8-bit, 24 kHz)
 *   haltest au [TYPE]   list registered AudioUnit components (all, or one four-letter type),
 *                       then try to open the HapticSynth unit (aumu/hsyn/appl)
 *   haltest mg KEY...   print MobileGestalt answers (plain or obfuscated key names)
 *   haltest aufmt       open HapticSynth and try output bus formats (needs haltest-ent)
 * The HAL calls are looked up with dlsym, since iOS has no public AudioObject API.
 */
#include <TargetConditionals.h>
#include <os/availability.h>
#undef API_UNAVAILABLE
#define API_UNAVAILABLE(...)
#undef API_AVAILABLE
#define API_AVAILABLE(...)
#undef API_DEPRECATED
#define API_DEPRECATED(...)
#include <CoreAudio/AudioHardware.h>
#include <AudioToolbox/AudioComponent.h>
#include <AudioToolbox/AudioUnitProperties.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef OSStatus (*GetSizeFn)(AudioObjectID, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *);
typedef OSStatus (*GetDataFn)(AudioObjectID, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *, void *);
static GetSizeFn GetSize;
static GetDataFn GetData;

static void
cfstr(AudioObjectID o, AudioObjectPropertySelector sel, char *out, size_t n)
{
	AudioObjectPropertyAddress a = {sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
	CFStringRef s = NULL;
	UInt32 sz = sizeof(s);
	snprintf(out, n, "?");
	if (GetData(o, &a, 0, NULL, &sz, &s) == 0 && s) {
		CFStringGetCString(s, out, (CFIndex)n, kCFStringEncodingUTF8);
		CFRelease(s);
	}
}

static UInt32
u32(AudioObjectID o, AudioObjectPropertySelector sel)
{
	AudioObjectPropertyAddress a = {sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
	UInt32 v = 0, sz = sizeof(v);
	return GetData(o, &a, 0, NULL, &sz, &v) == 0 ? v : 0xffffffffu;
}

static UInt32
nstreams(AudioObjectID o, AudioObjectPropertyScope scope)
{
	AudioObjectPropertyAddress a = {kAudioDevicePropertyStreams, scope, kAudioObjectPropertyElementMain};
	UInt32 sz = 0;
	return GetSize(o, &a, 0, NULL, &sz) == 0 ? sz / sizeof(AudioObjectID) : 0;
}

static int
list(AudioObjectPropertySelector sel)
{
	void *h = dlopen("/System/Library/Frameworks/CoreAudio.framework/CoreAudio", RTLD_NOW);
	if (h) {
		GetSize = (GetSizeFn)dlsym(h, "AudioObjectGetPropertyDataSize");
		GetData = (GetDataFn)dlsym(h, "AudioObjectGetPropertyData");
	}
	if (!GetSize || !GetData) {
		printf("no HAL client API: %s\n", dlerror());
		return 1;
	}
	AudioObjectPropertyAddress a = {sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
	UInt32 sz = 0;
	OSStatus r = GetSize(kAudioObjectSystemObject, &a, 0, NULL, &sz);
	printf("'%c%c%c%c': size %u -> %d\n", (char)(sel >> 24), (char)(sel >> 16), (char)(sel >> 8), (char)sel, sz, (int)r);
	if (r || !sz) {
		return 1;
	}
	AudioObjectID *ids = calloc(1, sz);
	if (!ids || GetData(kAudioObjectSystemObject, &a, 0, NULL, &sz, ids)) {
		return 1;
	}
	for (UInt32 i = 0; i < sz / sizeof(AudioObjectID); i++) {
		char name[128], uid[160];
		cfstr(ids[i], kAudioObjectPropertyName, name, sizeof(name));
		cfstr(ids[i], kAudioDevicePropertyDeviceUID, uid, sizeof(uid));
		UInt32 t = u32(ids[i], kAudioDevicePropertyTransportType);
		char tc[5] = {(char)(t >> 24), (char)(t >> 16), (char)(t >> 8), (char)t, 0};
		printf("  %u  %-28s uid %-40s transport '%s' out %u in %u\n", ids[i], name, uid, tc,
		    nstreams(ids[i], kAudioObjectPropertyScopeOutput), nstreams(ids[i], kAudioObjectPropertyScopeInput));
	}
	return 0;
}

static int
sine(int ms, int hz)
{
	int fd = open("/dev/vibpcm", O_WRONLY);
	if (fd < 0) {
		perror("/dev/vibpcm");
		return 1;
	}
	int n = ms * 24;
	int8_t *b = malloc((size_t)n);
	if (!b) {
		return 1;
	}
	for (int i = 0; i < n; i++) {
		b[i] = (int8_t)lrint(127.0 * sin(2.0 * M_PI * hz * i / 24000.0));
	}
	ssize_t w = write(fd, b, (size_t)n);
	printf("wrote %zd of %d samples (%d Hz)\n", w, n, hz);
	close(fd);
	return w == n ? 0 : 1;
}

static void
fcc(char out[5], OSType v)
{
	for (int i = 0; i < 4; i++) {
		char c = (char)((v >> (24 - 8 * i)) & 0xff);
		out[i] = (c >= 32 && c < 127) ? c : '?';
	}
	out[4] = 0;
}

static int
au(const char *type)
{
	AudioComponentDescription want = { 0 };
	if (type && strlen(type) == 4) {
		want.componentType = ((OSType)type[0] << 24) | ((OSType)type[1] << 16) | ((OSType)type[2] << 8) | (OSType)type[3];
	}
	printf("%u components match\n", (unsigned)AudioComponentCount(&want));
	AudioComponent c = NULL;
	while ((c = AudioComponentFindNext(c, &want)) != NULL) {
		AudioComponentDescription d;
		CFStringRef name = NULL;
		char t[5], st[5], m[5], buf[160] = "";
		AudioComponentGetDescription(c, &d);
		AudioComponentCopyName(c, &name);
		if (name) {
			CFStringGetCString(name, buf, sizeof buf, kCFStringEncodingUTF8);
			CFRelease(name);
		}
		fcc(t, d.componentType);
		fcc(st, d.componentSubType);
		fcc(m, d.componentManufacturer);
		printf("  %s/%s/%s flags 0x%x  %s\n", t, st, m, (unsigned)d.componentFlags, buf);
	}
	AudioComponentDescription hs = { 'aumu', 'hsyn', 'appl', 0, 0 };
	c = AudioComponentFindNext(NULL, &hs);
	printf("HapticSynth aumu/hsyn/appl: %s\n", c ? "found" : "NOT registered");
	if (c) {
		AudioComponentInstance inst = NULL;
		OSStatus e = AudioComponentInstanceNew(c, &inst);
		printf("  AudioComponentInstanceNew -> %d\n", (int)e);
		if (inst) {
			AudioComponentInstanceDispose(inst);
		}
	}
	return 0;
}

static int
mg(int n, char **keys)
{
	void *h = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
	CFTypeRef (*copy)(CFStringRef, CFDictionaryRef) = h ? (CFTypeRef (*)(CFStringRef, CFDictionaryRef))dlsym(h, "MGCopyAnswer") : NULL;
	if (!copy) {
		fprintf(stderr, "MGCopyAnswer not found\n");
		return 1;
	}
	for (int i = 0; i < n; i++) {
		CFStringRef k = CFStringCreateWithCString(NULL, keys[i], kCFStringEncodingUTF8);
		CFTypeRef v = copy(k, NULL);
		char buf[512] = "(null)";
		if (v) {
			CFStringRef d = CFCopyDescription(v);
			CFStringGetCString(d, buf, sizeof buf, kCFStringEncodingUTF8);
			CFRelease(d);
			CFRelease(v);
		}
		printf("%s = %s\n", keys[i], buf);
		CFRelease(k);
	}
	return 0;
}

static int
aufmt(void)
{
	AudioComponentDescription hs = { 'aumu', 'hsyn', 'appl', 0, 0 };
	AudioComponent c = AudioComponentFindNext(NULL, &hs);
	if (!c) {
		printf("HapticSynth not visible\n");
		return 1;
	}
	AudioComponentInstance u = NULL;
	OSStatus e = AudioComponentInstanceNew(c, &u);
	if (e || !u) {
		printf("InstanceNew -> %d\n", (int)e);
		return 1;
	}
	UInt32 n = 0, sz = sizeof n;
	e = AudioUnitGetProperty(u, kAudioUnitProperty_ElementCount, kAudioUnitScope_Output, 0, &n, &sz);
	printf("output elements: %u (err %d)\n", (unsigned)n, (int)e);
	for (UInt32 bus = 0; bus < (n ? n : 3); bus++) {
		AudioStreamBasicDescription cur = { 0 };
		sz = sizeof cur;
		e = AudioUnitGetProperty(u, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, bus, &cur, &sz);
		printf("bus %u current: err %d, %.0f Hz, %u ch, flags 0x%x, %u bytes/frame\n", (unsigned)bus, (int)e,
		    cur.mSampleRate, (unsigned)cur.mChannelsPerFrame, (unsigned)cur.mFormatFlags, (unsigned)cur.mBytesPerFrame);
		double rates[] = { 44100, 48000, 24000 };
		for (int r = 0; r < 3; r++) {
			for (UInt32 ch = 1; ch <= 2; ch++) {
				AudioStreamBasicDescription f = { 0 };
				f.mSampleRate = rates[r];
				f.mFormatID = kAudioFormatLinearPCM;
				f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved | kAudioFormatFlagsNativeEndian;
				f.mBytesPerPacket = 4;
				f.mFramesPerPacket = 1;
				f.mBytesPerFrame = 4;
				f.mChannelsPerFrame = ch;
				f.mBitsPerChannel = 32;
				e = AudioUnitSetProperty(u, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, bus, &f, sizeof f);
				printf("  set %.0f Hz %u ch -> %d\n", rates[r], (unsigned)ch, (int)e);
			}
		}
	}
	AudioComponentInstanceDispose(u);
	/* The haptic server's order: two output buses, bus 0 audio 2 ch 48 kHz, bus 1 haptic 1 ch. */
	double hz[] = { 44100, 48000 };
	for (int r = 0; r < 2; r++) {
		u = NULL;
		if (AudioComponentInstanceNew(c, &u) || !u) {
			return 1;
		}
		UInt32 two = 2;
		OSStatus ec = AudioUnitSetProperty(u, kAudioUnitProperty_ElementCount, kAudioUnitScope_Output, 0, &two, sizeof two);
		AudioStreamBasicDescription f = { 0 };
		f.mFormatID = kAudioFormatLinearPCM;
		f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved | kAudioFormatFlagsNativeEndian;
		f.mBytesPerPacket = f.mBytesPerFrame = 4;
		f.mFramesPerPacket = 1;
		f.mBitsPerChannel = 32;
		f.mSampleRate = 48000;
		f.mChannelsPerFrame = 2;
		OSStatus e0 = AudioUnitSetProperty(u, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &f, sizeof f);
		f.mSampleRate = hz[r];
		f.mChannelsPerFrame = 1;
		OSStatus e1 = AudioUnitSetProperty(u, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &f, sizeof f);
		printf("2 buses (count err %d): bus0 2ch 48000 -> %d, bus1 1ch %.0f -> %d\n", (int)ec, (int)e0, hz[r], (int)e1);
		AudioComponentInstanceDispose(u);
	}
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "list")) {
		AudioObjectPropertySelector sel = kAudioHardwarePropertyDevices;
		if (argc >= 3 && strlen(argv[2]) == 4) {
			sel = (AudioObjectPropertySelector)((unsigned char)argv[2][0] << 24 | (unsigned char)argv[2][1] << 16 |
			    (unsigned char)argv[2][2] << 8 | (unsigned char)argv[2][3]);
		}
		return list(sel);
	}
	if (argc >= 3 && !strcmp(argv[1], "sine")) {
		return sine(atoi(argv[2]), argc >= 4 ? atoi(argv[3]) : 205);
	}
	if (argc >= 2 && !strcmp(argv[1], "aufmt")) {
		return aufmt();
	}
	if (argc >= 3 && !strcmp(argv[1], "mg")) {
		return mg(argc - 2, argv + 2);
	}
	if (argc >= 2 && !strcmp(argv[1], "au")) {
		return au(argc >= 3 ? argv[2] : NULL);
	}
	fprintf(stderr, "usage: haltest list | haltest sine MS [HZ] | haltest au [TYPE] | haltest mg KEY...\n");
	return 2;
}
