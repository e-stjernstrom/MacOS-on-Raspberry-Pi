// SPDX-License-Identifier: GPL-3.0-or-later

// The Pi's sound devices in macOS: a CoreAudio server plug-in (the public AudioServerPlugIn interface) that shows each sound
// card of the Linux below as a device of its own, with its name, its sample rate, a volume and a mute. After guest/audio of iDroid.
//
// The other end is sound-link.py, at a Unix socket. One connection tells which devices there are, and says so again when one is
// plugged in or taken out. Each device that plays or records has a connection of its own while it does, with plain 16-bit samples.
//
//   first on every connection, from here:  u32 'IDSC', kind (0 list, 1 play, 2 record), device, frames a second
//   from the host, once the card runs:     u32 'IDOK'; it hangs up instead when the card cannot be used
//   on the list's, from the host:          'IDSL', count, then that many struct Told;   'IDSR', device, f32 parts per million
//
// The clock: a sound card's quartz and this computer's differ a little. sound-link.py sees how full the card's buffer is and
// says by how much time stamps should run faster or slower, so that nothing piles up or runs out. For a recording it is done here.
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define SOCKET_PATH "/private/var/idroid/sound.sock"
#define CHANNELS 2
#define FRAME (CHANNELS * 2)     // bytes of a frame on the socket
#define MAX_FRAMES 4096          // of one IO cycle
#define RING (1 << 14)           // frames kept of a recording
#define MIN_DB (-60.0f)
enum { kHello = 0x43534449, kList = 0x4c534449, kRate = 0x52534449, kReady = 0x4b4f4449 };  // 'IDSC' 'IDSL' 'IDSR' 'IDOK'
enum { kSlots = 16, kFirst = 16, kPerDevice = 8 };
enum { kDevice, kStream, kVolume, kMute };  // the objects of a device, counted from its first

typedef struct {
  uint32_t number, input, transport, rate, latency, spare[3];
  char uid[64], name[128], maker[64];
} Told;

typedef struct {
  _Atomic uint32_t base;  // number of its first object, 0: none here. The others are read only while it is set
  Told t;
  _Atomic int fd;
  _Atomic float volume, ppm;
  atomic_bool muted;
  uint32_t clients;       // guarded by gLock, as the clock is
  double sample, host, ticks;  // the last time stamp, and host ticks a frame
  // of the IO thread alone
  float gain;
  uint8_t cut[FRAME];
  uint32_t cut_from;      // bytes of a frame that did not fit in the socket: they go first the next time
  uint32_t in, out;       // a recording's ring
  bool flowing;
  float fill;
  int16_t* ring;
} Slot;

static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;   // short: the IO threads take it too
static pthread_mutex_t gStart = PTHREAD_MUTEX_INITIALIZER;  // one start or stop at a time; opening a card takes a while
static UInt32 gRefs;
static Slot gSlots[kSlots];
static int16_t gRings[kSlots][RING * CHANNELS];
static uint32_t gNext = kFirst;
static double gTicksPerSecond;

static Slot* find(AudioObjectID object, int* part) {
  for (int i = 0; i < kSlots; ++i) {
    uint32_t base = atomic_load(&gSlots[i].base);
    if (base && object >= base && object < base + kPerDevice) {
      *part = (int)(object - base);
      return &gSlots[i];
    }
  }
  return NULL;
}

// ---- the other end ----

static bool all(int fd, void* to, size_t n) {
  uint8_t* p = to;
  while (n) {
    ssize_t r = read(fd, p, n);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    p += r;
    n -= (size_t)r;
  }
  return true;
}

static int dial(uint32_t kind, uint32_t number, uint32_t rate) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1, size = 1 << 16;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  struct sockaddr_un a;
  memset(&a, 0, sizeof a);
  a.sun_len = sizeof a;
  a.sun_family = AF_UNIX;
  strlcpy(a.sun_path, SOCKET_PATH, sizeof a.sun_path);
  const uint32_t hello[4] = {kHello, kind, number, rate};
  if (connect(fd, &a, sizeof a) || write(fd, hello, sizeof hello) != sizeof hello) {
    close(fd);
    return -1;
  }
  if (kind) {
    uint32_t ready;
    if (!all(fd, &ready, sizeof ready) || ready != kReady) {
      close(fd);
      return -1;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);  // the IO thread never waits
  }
  return fd;
}

static void changed(AudioObjectID object, AudioObjectPropertySelector a, AudioObjectPropertySelector b) {
  const AudioObjectPropertyAddress what[2] = {
      {a, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
      {b, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}};
  if (gHost) gHost->PropertiesChanged(gHost, object, b ? 2 : 1, what);
}

// macOS keeps the volume of each device for us, under the device's own name
static float kept_volume(const char* uid) {
  float v = -1;
  CFStringRef key = CFStringCreateWithCString(NULL, uid, kCFStringEncodingUTF8);
  CFPropertyListRef was = NULL;
  if (key && gHost && gHost->CopyFromStorage(gHost, key, &was) == 0 && was) {
    if (CFGetTypeID(was) == CFNumberGetTypeID()) CFNumberGetValue(was, kCFNumberFloat32Type, &v);
    CFRelease(was);
  }
  if (key) CFRelease(key);
  return v >= 0 && v <= 1 ? v : 0.6f;
}

static void keep_volume(const char* uid, float v) {
  CFStringRef key = CFStringCreateWithCString(NULL, uid, kCFStringEncodingUTF8);
  CFNumberRef n = CFNumberCreate(NULL, kCFNumberFloat32Type, &v);
  if (key && n && gHost) gHost->WriteToStorage(gHost, key, n);
  if (key) CFRelease(key);
  if (n) CFRelease(n);
}

static void hang_up(Slot* s) {
  int fd = atomic_exchange(&s->fd, -1);
  if (fd >= 0) close(fd);
}

// A device that is still there keeps its objects, and what plays on it goes on. A change of its rate makes it a new one.
static void listed(const Told* list, uint32_t count) {
  bool news = false;
  pthread_mutex_lock(&gLock);
  for (int i = 0; i < kSlots; ++i) {
    Slot* s = &gSlots[i];
    if (!atomic_load(&s->base)) continue;
    bool there = false;
    for (uint32_t j = 0; j < count; ++j)
      if (!strcmp(list[j].uid, s->t.uid) && list[j].rate == s->t.rate && !strcmp(list[j].name, s->t.name)) {
        s->t.number = list[j].number;
        there = true;
      }
    if (there) continue;
    atomic_store(&s->base, 0);
    hang_up(s);
    s->clients = 0;
    news = true;
  }
  static int turn;  // a slot just left rests: the IO thread may still be in it
  for (uint32_t j = 0; j < count; ++j) {
    bool have = false;
    for (int i = 0; i < kSlots; ++i) have |= atomic_load(&gSlots[i].base) && !strcmp(gSlots[i].t.uid, list[j].uid);
    for (int i = 0; i < kSlots && !have; ++i) {
      Slot* s = &gSlots[turn++ % kSlots];
      if (atomic_load(&s->base)) continue;
      s->t = list[j];
      s->ring = gRings[s - gSlots];
      atomic_store(&s->volume, -1);
      atomic_store(&s->muted, false);
      atomic_store(&s->ppm, 0);
      s->clients = 0;
      atomic_store(&s->base, gNext);
      gNext += kPerDevice;
      news = have = true;
    }
  }
  pthread_mutex_unlock(&gLock);
  if (news) changed(kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList, kAudioObjectPropertyOwnedObjects);
}

static void* list_main(void* arg) {
  (void)arg;
  static Told list[kSlots];
  while (true) {
    int fd = dial(0, 0, 0);
    uint32_t head[3];
    while (fd >= 0 && all(fd, head, 8)) {
      if (head[0] == kList && head[1] <= kSlots) {
        if (!all(fd, list, head[1] * sizeof list[0])) break;
        for (uint32_t i = 0; i < head[1]; ++i) {
          Told* t = &list[i];
          t->uid[sizeof t->uid - 1] = t->name[sizeof t->name - 1] = t->maker[sizeof t->maker - 1] = 0;
          if (t->rate < 8000 || t->rate > 192000) t->rate = 48000;
        }
        listed(list, head[1]);
      } else if (head[0] == kRate) {
        float ppm;
        if (!all(fd, &ppm, sizeof ppm)) break;
        for (int i = 0; i < kSlots; ++i)
          if (atomic_load(&gSlots[i].base) && gSlots[i].t.number == head[1] && ppm > -2000 && ppm < 2000)
            atomic_store(&gSlots[i].ppm, ppm);
      } else {
        break;
      }
    }
    if (fd >= 0) {
      close(fd);
      listed(list, 0);  // the other end is gone, and its devices with it
    }
    usleep(500000);
  }
  return NULL;
}

// ---- properties ----

#define PUT(type, value)                                                    \
  do {                                                                      \
    *size = sizeof(type);                                                   \
    if (out) {                                                              \
      if (room < sizeof(type)) return kAudioHardwareBadPropertySizeError;   \
      *(type*)out = (value);                                                \
    }                                                                       \
    return kAudioHardwareNoError;                                           \
  } while (0)
#define TEXT(s)                                                             \
  do {                                                                      \
    *size = sizeof(CFStringRef);                                            \
    if (out) {                                                              \
      if (room < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError; \
      *(CFStringRef*)out = CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8); \
    }                                                                       \
    return kAudioHardwareNoError;                                           \
  } while (0)

static OSStatus several(const void* items, UInt32 count, UInt32 each, UInt32 room, UInt32* size, void* out) {
  UInt32 n = out && room / each < count ? room / each : count;
  if (out) memcpy(out, items, (size_t)n * each);
  *size = n * each;
  return kAudioHardwareNoError;
}

static float to_db(float v) { return v <= 0 ? MIN_DB : 40 * log10f(v) < MIN_DB ? MIN_DB : 40 * log10f(v); }
static float from_db(float db) { return db <= MIN_DB ? 0 : db >= 0 ? 1 : powf(10, db / 40); }

static float volume_of(Slot* s) {
  float v = atomic_load(&s->volume);
  if (v < 0) atomic_store(&s->volume, v = kept_volume(s->t.uid));
  return v;
}

static OSStatus of_plugin(const AudioObjectPropertyAddress* a, UInt32 qsize, const void* q, UInt32 room, UInt32* size, void* out) {
  switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioPlugInClassID);
    case kAudioObjectPropertyOwner: PUT(AudioObjectID, kAudioObjectUnknown);
    case kAudioObjectPropertyManufacturer: TEXT("iDroid");
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList: {
      AudioObjectID now[kSlots];
      UInt32 n = 0;
      for (int i = 0; i < kSlots; ++i)
        if ((now[n] = atomic_load(&gSlots[i].base))) ++n;
      return several(now, n, sizeof now[0], room, size, out);
    }
    case kAudioPlugInPropertyBoxList: return several(NULL, 0, 4, room, size, NULL);
    case kAudioPlugInPropertyTranslateUIDToBox: PUT(AudioObjectID, kAudioObjectUnknown);
    case kAudioPlugInPropertyTranslateUIDToDevice: {
      char uid[64] = "";
      AudioObjectID found = kAudioObjectUnknown;
      if (qsize == sizeof(CFStringRef) && q) CFStringGetCString(*(CFStringRef*)q, uid, sizeof uid, kCFStringEncodingUTF8);
      for (int i = 0; i < kSlots; ++i)
        if (atomic_load(&gSlots[i].base) && !strcmp(uid, gSlots[i].t.uid)) found = gSlots[i].base;
      PUT(AudioObjectID, found);
    }
    case kAudioPlugInPropertyResourceBundle: TEXT("");
  }
  return kAudioHardwareUnknownPropertyError;
}

static AudioStreamBasicDescription format_of(const Slot* s) {
  return (AudioStreamBasicDescription){
      .mSampleRate = s->t.rate, .mFormatID = kAudioFormatLinearPCM,
      .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
      .mBytesPerPacket = CHANNELS * 4, .mFramesPerPacket = 1, .mBytesPerFrame = CHANNELS * 4,
      .mChannelsPerFrame = CHANNELS, .mBitsPerChannel = 32};
}

static OSStatus property(AudioObjectID object, const AudioObjectPropertyAddress* a, UInt32 qsize, const void* q, UInt32 room,
                         UInt32* size, void* out) {
  if (object == kAudioObjectPlugInObject) return of_plugin(a, qsize, q, room, size, out);
  int part;
  Slot* s = find(object, &part);
  if (!s || part > kMute) return kAudioHardwareBadObjectError;
  const AudioObjectID base = object - (AudioObjectID)part;
  const bool input = s->t.input;
  const AudioObjectPropertyScope own = input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
  const bool here = a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == own;
  const AudioObjectID objects[3] = {base + kStream, base + kVolume, base + kMute};
  if (a->mSelector == kAudioObjectPropertyOwner) PUT(AudioObjectID, part == kDevice ? kAudioObjectPlugInObject : base);
  if (part != kDevice && a->mSelector == kAudioObjectPropertyOwnedObjects) return several(NULL, 0, 4, room, size, NULL);
  if (part == kDevice) switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioDeviceClassID);
    case kAudioObjectPropertyName: TEXT(s->t.name);
    case kAudioObjectPropertyManufacturer: TEXT(s->t.maker);
    case kAudioDevicePropertyDeviceUID: TEXT(s->t.uid);
    case kAudioDevicePropertyModelUID: TEXT(s->t.name);
    case kAudioObjectPropertyOwnedObjects: return several(objects, here ? 3 : 0, 4, room, size, out);
    case kAudioDevicePropertyStreams: return several(objects, here ? 1 : 0, 4, room, size, out);
    case kAudioObjectPropertyControlList: return several(objects + 1, here ? 2 : 0, 4, room, size, out);
    case kAudioDevicePropertyTransportType: PUT(UInt32, s->t.transport);
    case kAudioDevicePropertyRelatedDevices: return several(&base, 1, 4, room, size, out);
    case kAudioDevicePropertyClockDomain: PUT(UInt32, 0);
    case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, 1);
    case kAudioDevicePropertyDeviceIsRunning: PUT(UInt32, s->clients > 0);
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: PUT(UInt32, here);
    case kAudioDevicePropertyLatency: PUT(UInt32, here ? s->t.latency : 0);
    case kAudioDevicePropertySafetyOffset: PUT(UInt32, 0);
    case kAudioDevicePropertyClockIsStable: PUT(UInt32, 1);
    case kAudioDevicePropertyNominalSampleRate: PUT(Float64, s->t.rate);
    case kAudioDevicePropertyAvailableNominalSampleRates: {
      const AudioValueRange r = {s->t.rate, s->t.rate};
      return several(&r, 1, sizeof r, room, size, out);
    }
    case kAudioDevicePropertyIsHidden: PUT(UInt32, 0);
    case kAudioDevicePropertyZeroTimeStampPeriod: PUT(UInt32, s->t.rate / 10);
    case kAudioDevicePropertyPreferredChannelsForStereo: {
      const UInt32 lr[2] = {1, 2};
      if (out && room < sizeof lr) return kAudioHardwareBadPropertySizeError;
      return several(lr, 2, 4, room, size, out);
    }
    case kAudioDevicePropertyPreferredChannelLayout: {
      const UInt32 n = offsetof(AudioChannelLayout, mChannelDescriptions) + CHANNELS * sizeof(AudioChannelDescription);
      *size = n;
      if (!out) return kAudioHardwareNoError;
      if (room < n) return kAudioHardwareBadPropertySizeError;
      AudioChannelLayout* l = out;
      memset(l, 0, n);
      l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
      l->mNumberChannelDescriptions = CHANNELS;
      l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
      l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
      return kAudioHardwareNoError;
    }
  }
  if (part == kStream) switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioStreamClassID);
    case kAudioStreamPropertyIsActive: PUT(UInt32, 1);
    case kAudioStreamPropertyDirection: PUT(UInt32, input);
    case kAudioStreamPropertyTerminalType:
      PUT(UInt32, input ? kAudioStreamTerminalTypeMicrophone : s->t.transport == kAudioDeviceTransportTypeHDMI
                      ? kAudioStreamTerminalTypeHDMI : kAudioStreamTerminalTypeSpeaker);
    case kAudioStreamPropertyStartingChannel: PUT(UInt32, 1);
    case kAudioStreamPropertyLatency: PUT(UInt32, 0);
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat: PUT(AudioStreamBasicDescription, format_of(s));
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats: {
      const AudioStreamRangedDescription f = {format_of(s), {s->t.rate, s->t.rate}};
      return several(&f, 1, sizeof f, room, size, out);
    }
  }
  if (part == kVolume) switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioLevelControlClassID);
    case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioVolumeControlClassID);
    case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, own);
    case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
    case kAudioLevelControlPropertyScalarValue: PUT(Float32, volume_of(s));
    case kAudioLevelControlPropertyDecibelValue: PUT(Float32, to_db(volume_of(s)));
    case kAudioLevelControlPropertyDecibelRange: {
      const AudioValueRange r = {MIN_DB, 0};
      PUT(AudioValueRange, r);
    }
    case kAudioLevelControlPropertyConvertScalarToDecibels: PUT(Float32, to_db(*(Float32*)out));
    case kAudioLevelControlPropertyConvertDecibelsToScalar: PUT(Float32, from_db(*(Float32*)out));
  }
  if (part == kMute) switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioBooleanControlClassID);
    case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioMuteControlClassID);
    case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, own);
    case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
    case kAudioBooleanControlPropertyValue: PUT(UInt32, atomic_load(&s->muted));
  }
  return kAudioHardwareUnknownPropertyError;
}

static bool settable(AudioObjectID object, AudioObjectPropertySelector what) {
  int part;
  if (object == kAudioObjectPlugInObject || !find(object, &part)) return false;
  switch (part) {
    case kDevice: return what == kAudioDevicePropertyNominalSampleRate;
    case kStream:
      return what == kAudioStreamPropertyIsActive || what == kAudioStreamPropertyVirtualFormat || what == kAudioStreamPropertyPhysicalFormat;
    case kVolume: return what == kAudioLevelControlPropertyScalarValue || what == kAudioLevelControlPropertyDecibelValue;
    default: return what == kAudioBooleanControlPropertyValue;
  }
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t client, const AudioObjectPropertyAddress* a) {
  UInt32 size;
  return property(object, a, 0, NULL, 0, &size, NULL) == kAudioHardwareNoError;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t client,
                                   const AudioObjectPropertyAddress* a, Boolean* yes) {
  UInt32 size;
  *yes = settable(object, a->mSelector);
  return property(object, a, 0, NULL, 0, &size, NULL);
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t client,
                                    const AudioObjectPropertyAddress* a, UInt32 qsize, const void* q, UInt32* size) {
  return property(object, a, qsize, q, 0, size, NULL);
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress* a, UInt32 qsize, const void* q, UInt32 room, UInt32* size, void* out) {
  return out ? property(object, a, qsize, q, room, size, out) : kAudioHardwareIllegalOperationError;
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t client, const AudioObjectPropertyAddress* a,
                                UInt32 qsize, const void* q, UInt32 size, const void* in) {
  int part;
  Slot* s = object == kAudioObjectPlugInObject ? NULL : find(object, &part);
  if (!s) return kAudioHardwareBadObjectError;
  if (!settable(object, a->mSelector)) return kAudioHardwareUnsupportedOperationError;
  if (part == kDevice) {
    if (size != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
    return *(const Float64*)in == s->t.rate ? kAudioHardwareNoError : kAudioHardwareIllegalOperationError;
  }
  if (part == kStream) {
    if (a->mSelector == kAudioStreamPropertyIsActive) return kAudioHardwareNoError;
    if (size != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
    const AudioStreamBasicDescription *f = in, own = format_of(s);
    bool same = f->mSampleRate == own.mSampleRate && f->mFormatID == own.mFormatID && f->mFormatFlags == own.mFormatFlags &&
                f->mChannelsPerFrame == own.mChannelsPerFrame && f->mBitsPerChannel == own.mBitsPerChannel;
    return same ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
  }
  if (size != 4) return kAudioHardwareBadPropertySizeError;
  if (part == kMute) {
    const bool on = *(const UInt32*)in != 0;
    if (atomic_exchange(&s->muted, on) != on) changed(object, kAudioBooleanControlPropertyValue, 0);
    return kAudioHardwareNoError;
  }
  float v = *(const Float32*)in;
  if (a->mSelector == kAudioLevelControlPropertyDecibelValue) v = from_db(v);
  v = v > 0 ? v < 1 ? v : 1 : 0;  // not a number: 0
  if (atomic_exchange(&s->volume, v) != v) {
    changed(object, kAudioLevelControlPropertyScalarValue, kAudioLevelControlPropertyDecibelValue);
    keep_volume(s->t.uid, v);
  }
  return kAudioHardwareNoError;
}

// ---- sound ----

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client) {
  int part;
  Slot* s = find(device, &part);
  if (!s || part != kDevice) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gStart);
  int fd = -1;
  if (s->clients == 0) {
    fd = dial(s->t.input ? 2 : 1, s->t.number, s->t.rate);
    if (fd < 0) {
      pthread_mutex_unlock(&gStart);
      return kAudioHardwareUnspecifiedError;
    }
  }
  pthread_mutex_lock(&gLock);
  if (s->clients++ == 0) {
    s->sample = 0;
    s->host = (double)mach_absolute_time();
    s->ticks = gTicksPerSecond / s->t.rate;
    s->gain = 0;
    s->cut_from = s->in = s->out = 0;
    s->flowing = false;
    s->fill = 0;
    (void)volume_of(s);
    hang_up(s);
    atomic_store(&s->fd, fd);
    fd = -1;
  }
  pthread_mutex_unlock(&gLock);
  pthread_mutex_unlock(&gStart);
  if (fd >= 0) close(fd);
  return kAudioHardwareNoError;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client) {
  int part;
  Slot* s = find(device, &part);
  if (!s || part != kDevice) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gStart);
  pthread_mutex_lock(&gLock);
  if (s->clients && --s->clients == 0) hang_up(s);
  pthread_mutex_unlock(&gLock);
  pthread_mutex_unlock(&gStart);
  return kAudioHardwareNoError;
}

// A time stamp every tenth of a second. How long a frame lasts follows the sound card, a little at each stamp.
static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, Float64* sample, UInt64* host,
                                 UInt64* seed) {
  int part;
  Slot* s = find(device, &part);
  if (!s || part != kDevice) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
  const double now = (double)mach_absolute_time(), period = s->t.rate / 10;
  while (now >= s->host + period * s->ticks) {
    const double late = (now - s->host) / (period * s->ticks);
    const double n = late > 4 ? (double)(uint64_t)late : 1;  // after a long wait all at once
    s->sample += n * period;
    s->host += n * period * s->ticks;
    s->ticks = gTicksPerSecond / (s->t.rate * (1 + 1e-6 * (double)atomic_load(&s->ppm)));
  }
  *sample = s->sample;
  *host = (UInt64)s->host;
  *seed = 1;
  pthread_mutex_unlock(&gLock);
  return kAudioHardwareNoError;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, UInt32 op, Boolean* will,
                                  Boolean* in_place) {
  int part;
  Slot* s = find(device, &part);
  *will = s && op == (s->t.input ? kAudioServerPlugInIOOperationReadInput : kAudioServerPlugInIOOperationWriteMix);
  *in_place = true;
  return kAudioHardwareNoError;
}

static void play(Slot* s, int fd, const Float32* in, UInt32 frames, float to) {
  int16_t pcm[MAX_FRAMES * CHANNELS];
  float g = s->gain;
  const float step = (to - g) / (float)frames;  // a jump of the volume would click
  for (UInt32 i = 0; i < frames; ++i, g += step)
    for (int c = 0; c < CHANNELS; ++c) {
      float v = in[i * CHANNELS + c] * g;
      v = v > 1 ? 1 : v < -1 ? -1 : v;
      pcm[i * CHANNELS + c] = (int16_t)(v * 32767);
    }
  s->gain = to;
  if (s->cut_from) {
    ssize_t w = write(fd, s->cut + s->cut_from, FRAME - s->cut_from);
    if (w <= 0) return;  // no room: this cycle is lost, whole frames only
    s->cut_from = (s->cut_from + (uint32_t)w) % FRAME;
    if (s->cut_from) return;
  }
  ssize_t w = write(fd, pcm, frames * FRAME);
  if (w > 0 && w % FRAME) {
    memcpy(s->cut, (uint8_t*)pcm + w / FRAME * FRAME, FRAME);
    s->cut_from = (uint32_t)(w % FRAME);
  }
}

static void record(Slot* s, int fd, Float32* out, UInt32 frames, float to) {
  uint8_t* ring = (uint8_t*)s->ring;
  const uint32_t bytes = RING * FRAME;
  while (true) {  // in and out count bytes
    uint32_t free = bytes - (s->in - s->out), at = s->in % bytes, n = bytes - at < free ? bytes - at : free;
    ssize_t r = n ? read(fd, ring + at, n) : 0;
    if (r <= 0) break;
    s->in += (uint32_t)r;
  }
  const uint32_t cushion = s->t.rate / 50, have = (s->in - s->out) / FRAME;  // 20 ms
  if (!s->flowing && have >= frames + cushion) {
    s->flowing = true;
    s->out += (have - frames - cushion) * FRAME;
    s->fill = (float)cushion;
  }
  if (have < frames || !s->flowing) {
    s->flowing = false;
    memset(out, 0, (size_t)frames * CHANNELS * 4);
    return;
  }
  const float step = (to - s->gain) / (float)frames;
  for (UInt32 i = 0; i < frames; ++i, s->gain += step, s->out += FRAME) {
    int16_t f[CHANNELS];
    memcpy(f, ring + s->out % bytes, FRAME);
    for (int c = 0; c < CHANNELS; ++c) out[i * CHANNELS + c] = (float)f[c] / 32768 * s->gain;
  }
  s->gain = to;
  // too much left: the card is ahead of the clock, so the clock goes faster. 10 ms too much: 200 millionths
  s->fill += ((float)(have - frames) - s->fill) * 0.01f;
  float ppm = (s->fill - (float)cushion) / (float)s->t.rate * 20000;
  atomic_store(&s->ppm, ppm > 1000 ? 1000 : ppm < -1000 ? -1000 : ppm);
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID device, AudioObjectID stream, UInt32 client, UInt32 op,
                              UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle, void* buffer, void* second) {
  int part;
  Slot* s = find(device, &part);
  if (!s || !buffer || !frames || frames > MAX_FRAMES) return kAudioHardwareNoError;
  const int fd = atomic_load(&s->fd);
  const float v = atomic_load(&s->volume), to = atomic_load(&s->muted) || v < 0 ? 0 : v * v;
  if (op == kAudioServerPlugInIOOperationWriteMix && !s->t.input) {
    if (fd >= 0) play(s, fd, buffer, frames, to);
  } else if (op == kAudioServerPlugInIOOperationReadInput && s->t.input) {
    if (fd >= 0) record(s, fd, buffer, frames, to);
    else memset(buffer, 0, (size_t)frames * CHANNELS * 4);
  }
  return kAudioHardwareNoError;
}

// ---- the plug-in ----

static ULONG AddRef(void* d) { return __atomic_add_fetch(&gRefs, 1, __ATOMIC_RELAXED); }
static ULONG Release(void* d) { return gRefs ? __atomic_sub_fetch(&gRefs, 1, __ATOMIC_RELAXED) : 0; }

static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host) {
  gHost = host;
  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  gTicksPerSecond = 1e9 * tb.denom / tb.numer;
  signal(SIGPIPE, SIG_IGN);
  for (int i = 0; i < kSlots; ++i) atomic_store(&gSlots[i].fd, -1);
  pthread_t t;
  if (pthread_create(&t, NULL, list_main, NULL) == 0) pthread_detach(t);
  return kAudioHardwareNoError;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef x, const AudioServerPlugInClientInfo* c, AudioObjectID* o) {
  return kAudioHardwareUnsupportedOperationError;
}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID device) { return kAudioHardwareUnsupportedOperationError; }
static OSStatus Client(AudioServerPlugInDriverRef d, AudioObjectID device, const AudioServerPlugInClientInfo* c) { return 0; }
static OSStatus Configuration(AudioServerPlugInDriverRef d, AudioObjectID device, UInt64 action, void* info) { return 0; }
static OSStatus Bracket(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, UInt32 op, UInt32 frames,
                        const AudioServerPlugInIOCycleInfo* cycle) {
  return 0;
}

static HRESULT QueryInterface(void* d, REFIID iid, LPVOID* out);
static AudioServerPlugInDriverInterface gInterface = {
    NULL, QueryInterface, AddRef, Release, Initialize, CreateDevice, DestroyDevice, Client, Client, Configuration, Configuration,
    HasProperty, IsPropertySettable, GetPropertyDataSize, GetPropertyData, SetPropertyData, StartIO, StopIO, GetZeroTimeStamp,
    WillDoIOOperation, Bracket, DoIOOperation, Bracket};
static AudioServerPlugInDriverInterface* gInterfacePtr = &gInterface;

static HRESULT QueryInterface(void* d, REFIID iid, LPVOID* out) {
  CFUUIDRef wanted = CFUUIDCreateFromUUIDBytes(NULL, iid);
  const bool ours = CFEqual(wanted, IUnknownUUID) || CFEqual(wanted, kAudioServerPlugInDriverInterfaceUUID);
  CFRelease(wanted);
  *out = ours ? &gInterfacePtr : NULL;
  if (ours) AddRef(d);
  return ours ? S_OK : E_NOINTERFACE;
}

// The factory named in Info.plist (CFPlugInFactories).
void* IDroidAudio_Create(CFAllocatorRef allocator, CFUUIDRef type) {
  return CFEqual(type, kAudioServerPlugInTypeUUID) ? &gInterfacePtr : NULL;
}
