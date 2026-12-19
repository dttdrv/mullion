// Metal Reflex for Direct3D: NVIDIA Reflex's low latency mode on Metal, and the same pacing for programs that never
// ask for it. One controller for the process, here, where Direct3D 11, Direct3D 12 and NVAPI all reach it.
//
// What a low latency mode is for: a game that is limited by the GPU runs ahead of it. It simulates and submits frame
// N+1 while the GPU still draws frame N, so the frame waits, finished, in a queue, and what it shows is older by that
// wait when it reaches the screen. The remedy is to start each frame later: just late enough that its submission
// arrives as the GPU becomes free. The frame rate stays what the GPU gives; the input a frame was built from is newer.
//
// How it is done here:
//  - A swap chain says when it presented a frame (WMTLatencyPresented) and its queue says when the GPU finished one
//    (WMTLatencyFinished). The time from a present, or from the end of the frame before it if that is later, to the
//    frame's end is the GPU's time for a frame, of which an average is kept.
//  - From the end of a sleep to the present, an average of the time the program needs to make a frame.
//  - A sleep (NvAPI_D3D_Sleep, or the end of a present when the mode is forced) lasts until "GPU free" minus "time to
//    make a frame", less a small slack so that an estimate that is a little short costs a short queue and not an idle
//    GPU. A program that is limited by its CPU does not sleep at all.
//  - minimumIntervalUs is a frame limiter: a sleep never ends sooner than that after the last one ended.
//  - Boost: Apple GPUs have no clock to hold high. With boost on, the process asks macOS for its lowest latency tier
//    (no timer coalescing) and the last part of each sleep is spent spinning so it ends on time.
//
// METALSHARP_REFLEX=1 turns the mode on for every program (2: with boost), METALSHARP_REFLEX_FPS=<n> adds a limit. A
// program's own NvAPI_D3D_SetSleepMode then decides instead. METALSHARP_REFLEX=off: no program's mode is taken. The
// same variables steer MetalVulkan's Metal Reflex (MoltenVK, VK_NV_low_latency2).
#define WINEMETAL_API __declspec(dllexport)

#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "winemetal.h"

NTSYSAPI NTSTATUS WINAPI NtDelayExecution(BOOLEAN, const LARGE_INTEGER *);

#define WARMUP 8u                  // frames before anything is delayed
#define LONGEST_SLEEP 100000000ull // a prediction is never trusted for more than this
#define OUTLIER 1000000000ull      // a frame that took a second is a loading screen
#define IN_FLIGHT 16u

static SRWLOCK latency_lock = SRWLOCK_INIT;
static struct {
  int read;         // the environment was read
  int off;          // METALSHARP_REFLEX=off
  int forced;       // the sleeps are the controller's own, at the end of each present
  int low_latency;
  int boost;
  uint64_t min_interval;
  uint64_t cpu, gpu; // averages, in ns
  uint32_t cpu_samples, gpu_samples;
  uint64_t gpu_free;  // when the GPU is expected to have finished everything presented so far
  uint64_t last_wake, last_end;
  uint64_t presents[IN_FLIGHT]; // when the frames in flight were presented, oldest first
  uint32_t in_flight;
  uint64_t frames, sleeps, slept;
} latency;

static uint64_t
latency_now(void) {
  static LARGE_INTEGER frequency;
  LARGE_INTEGER now;
  if (!frequency.QuadPart)
    QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&now);
  return (uint64_t)(now.QuadPart / frequency.QuadPart) * 1000000000ull +
         (uint64_t)(now.QuadPart % frequency.QuadPart) * 1000000000ull / (uint64_t)frequency.QuadPart;
}

static uint64_t
latency_average(uint64_t average, uint64_t sample, uint32_t *samples) {
  return (*samples)++ ? (average * 4 + sample) / 5 : sample;
}

static void
latency_set(int low_latency, int boost, uint64_t min_interval) {
  latency.low_latency = low_latency;
  latency.min_interval = min_interval;
  if (boost != latency.boost) {
    latency.boost = boost;
    WMTSetLatencyBoost(boost);
  }
}

// with the lock held
static void
latency_read_environment(void) {
  char mode[16] = "", limit[16] = "";
  int level = 0, fps = 0;
  if (latency.read)
    return;
  latency.read = 1;
  if (GetEnvironmentVariableA("METALSHARP_REFLEX", mode, sizeof(mode)) >= sizeof(mode))
    mode[0] = 0;
  if (GetEnvironmentVariableA("METALSHARP_REFLEX_FPS", limit, sizeof(limit)) >= sizeof(limit))
    limit[0] = 0;
  if (!lstrcmpiA(mode, "off")) {
    latency.off = 1;
    return;
  }
  for (const char *c = mode; *c >= '0' && *c <= '9'; c++)
    level = level * 10 + (*c - '0');
  for (const char *c = limit; *c >= '0' && *c <= '9' && fps < 100000; c++)
    fps = fps * 10 + (*c - '0');
  if (level <= 0 && fps <= 0)
    return;
  latency.forced = 1;
  latency_set(level >= 1, level >= 2, fps > 0 ? 1000000000ull / (uint64_t)fps : 0);
}

// when a sleep that begins at `now` ends. with the lock held
static uint64_t
latency_wake_time(uint64_t now) {
  uint64_t wake = now;
  if (latency.low_latency && latency.cpu_samples >= WARMUP && latency.gpu_samples >= WARMUP) {
    uint64_t slack = latency.cpu / 8 > 300000 ? latency.cpu / 8 : 300000;
    uint64_t lead = latency.cpu + slack;
    if (latency.gpu_free > now + lead)
      wake = latency.gpu_free - lead < now + LONGEST_SLEEP ? latency.gpu_free - lead : now + LONGEST_SLEEP;
  }
  if (latency.min_interval && latency.last_wake && wake < latency.last_wake + latency.min_interval)
    wake = latency.last_wake + latency.min_interval;
  return wake;
}

// a wait is late by a part of its length, so a long one is taken in halves: each is late by a part of what is left
// only. with boost, the last half millisecond is spent spinning
static void
latency_wait_until(uint64_t wake, int boost) {
  const uint64_t spin = boost ? 500000 : 0;
  for (;;) {
    uint64_t now = latency_now();
    uint64_t left;
    LARGE_INTEGER delay;
    if (now >= wake)
      return;
    left = wake - now;
    if (left <= spin) {
      YieldProcessor();
      continue;
    }
    left -= spin;
    delay.QuadPart = -(LONGLONG)((left > 2000000 ? left / 2 : left) / 100 + 1);
    NtDelayExecution(FALSE, &delay);
  }
}

static void
latency_sleep(void) {
  uint64_t began = latency_now(), now, wake;
  int boost;
  AcquireSRWLockExclusive(&latency_lock);
  wake = latency_wake_time(began);
  boost = latency.boost;
  ReleaseSRWLockExclusive(&latency_lock);
  if (wake > began)
    latency_wait_until(wake, boost);
  now = latency_now();
  AcquireSRWLockExclusive(&latency_lock);
  // a wait that ran a little over counts from when it was due: otherwise a frame limit drifts by every overrun
  latency.last_wake = wake > began && now - wake < 10000000 ? wake : now;
  latency.sleeps++;
  latency.slept += now - began;
  ReleaseSRWLockExclusive(&latency_lock);
}

WINEMETAL_API void
WMTLatencySetSleepMode(bool low_latency, bool boost, uint32_t min_interval_us) {
  AcquireSRWLockExclusive(&latency_lock);
  latency_read_environment();
  if (!latency.off) {
    // the program's own mode decides from here on, and its own sleeps
    latency.forced = 0;
    latency_set(low_latency, boost, (uint64_t)min_interval_us * 1000);
  }
  ReleaseSRWLockExclusive(&latency_lock);
}

WINEMETAL_API void
WMTLatencyGetSleepMode(bool *low_latency, bool *boost, uint32_t *min_interval_us) {
  AcquireSRWLockExclusive(&latency_lock);
  latency_read_environment();
  *low_latency = latency.low_latency;
  *boost = latency.boost;
  *min_interval_us = (uint32_t)(latency.min_interval / 1000);
  ReleaseSRWLockExclusive(&latency_lock);
}

WINEMETAL_API void
WMTLatencySleep(void) {
  int forced;
  AcquireSRWLockExclusive(&latency_lock);
  latency_read_environment();
  forced = latency.forced;
  ReleaseSRWLockExclusive(&latency_lock);
  // a forced mode sleeps at each present: a program's sleep on top of that would be a second one for the frame
  if (!forced)
    latency_sleep();
}

WINEMETAL_API void
WMTLatencyPresented(void) {
  uint64_t now = latency_now();
  int forced;
  AcquireSRWLockExclusive(&latency_lock);
  latency_read_environment();
  if (latency.last_wake && now > latency.last_wake && now - latency.last_wake < OUTLIER)
    latency.cpu = latency_average(latency.cpu, now - latency.last_wake, &latency.cpu_samples);
  if (latency.in_flight == IN_FLIGHT) {
    // more frames than a queue holds were never finished (a swap chain that was let go): the oldest is forgotten
    for (uint32_t i = 1; i < IN_FLIGHT; i++)
      latency.presents[i - 1] = latency.presents[i];
    latency.in_flight--;
  }
  latency.presents[latency.in_flight++] = now;
  latency.gpu_free = (now > latency.gpu_free ? now : latency.gpu_free) + latency.gpu;
  latency.frames++;
  forced = latency.forced;
  ReleaseSRWLockExclusive(&latency_lock);
  if (forced)
    latency_sleep();
}

WINEMETAL_API void
WMTLatencyFinished(void) {
  uint64_t now = latency_now();
  AcquireSRWLockExclusive(&latency_lock);
  if (latency.in_flight) {
    uint64_t presented = latency.presents[0];
    uint64_t began = presented > latency.last_end ? presented : latency.last_end;
    for (uint32_t i = 1; i < latency.in_flight; i++)
      latency.presents[i - 1] = latency.presents[i];
    latency.in_flight--;
    if (now > began && now - began < OUTLIER)
      latency.gpu = latency_average(latency.gpu, now - began, &latency.gpu_samples);
    latency.last_end = now;
    // the frames still in flight run one after the other from here
    latency.gpu_free = now + latency.gpu * latency.in_flight;
  }
  ReleaseSRWLockExclusive(&latency_lock);
}

WINEMETAL_API void
WMTLatencyGetStatistics(struct WMTLatencyStatistics *statistics) {
  AcquireSRWLockExclusive(&latency_lock);
  statistics->frames = latency.frames;
  statistics->sleeps = latency.sleeps;
  statistics->slept_ns = latency.slept;
  statistics->cpu_ns = latency.cpu;
  statistics->gpu_ns = latency.gpu;
  statistics->in_flight = latency.in_flight;
  statistics->forced = latency.forced;
  ReleaseSRWLockExclusive(&latency_lock);
}
