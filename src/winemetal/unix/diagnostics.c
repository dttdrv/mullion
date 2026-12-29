#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include "bridge_internal.h"


obj_handle_t unix_DispatchData_alloc_init(uint64_t native_ptr, uint64_t length) { return (obj_handle_t)dispatch_data_create((void *)native_ptr, length, NULL, NULL); }

uint64_t unix_WMTDiagNow(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }

obj_handle_t
unix_DispatchData_takeBitcode(uint64_t bitcode) {
  struct SM50_COMPILED_BITCODE bytes;
  SM50GetCompiledBitcode((sm50_bitcode_t)bitcode, &bytes);
  // the default destructor copies the bytes before returning, even if the library later fails to load.
  dispatch_data_t data = dispatch_data_create(bytes.Data, bytes.Size, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  SM50DestroyBitcode((sm50_bitcode_t)bitcode);
  return (obj_handle_t)data;
}


uint64_t
unix_MTLLogContainer_enumerate(obj_handle_t logs, uint64_t start, uint64_t buffer_size, obj_handle_t *buffer_out) {
  uint64_t count = 0;
  uint64_t read = 0;
  id *buffer = (id *)buffer_out;
  for (id _ in (id<MTLLogContainer>)logs) {
    if (count >= start) {
      if (count < start + buffer_size) {
        buffer[count - start] = _;
        read++;
      } else {
        break;
      }
    }
    count++;
  }
  return read;
}

uint32_t
unix_WMTDiagWrite(const char *directory, const char *lines, uint64_t length) {
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static FILE *file;
  static bool opened;
  uint32_t ret = getpid();
  if (!lines)
    return ret;
  pthread_mutex_lock(&lock);
  if (!opened) {
    opened = true;
    NSString *path = [NSString stringWithFormat:@"%s/mullion-%u.diag", directory, ret];
    file = fopen(path.fileSystemRepresentation, "w");
    if (!file)
      perror("mullion-diag: open record");
  }
  if (!file || fwrite(lines, 1, length, file) != length || fflush(file)) {
    ret = 0;
    if (file)
      perror("mullion-diag: write record");
  }
  pthread_mutex_unlock(&lock);
  return ret;
}

// MULLION_TRACE's log: one file for the process, whose DLLs each write their categories' lines through here, each line
// after its time in ms since the log was opened
static pthread_mutex_t trace_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *trace_file;
static uint64_t trace_started;

static double
trace_ms(void) {
  static mach_timebase_info_data_t timebase;
  if (!timebase.denom)
    mach_timebase_info(&timebase);
  return (double)(mach_absolute_time() - trace_started) * timebase.numer / timebase.denom / 1e6;
}

// the lines go to the file as they come and reach the disk within a second (trace_flusher); a GPU line, a warning or an
// error reaches it at once, so a process that ends or hangs right after has them
static void
trace_lines(const char *lines, uint64_t length) {
  double ms = trace_ms();
  bool now = false;
  for (const char *line = lines, *end = lines + length; line < end;) {
    const char *newline = memchr(line, '\n', end - line);
    const char *next = newline ? newline + 1 : end;
    int size = (int)((newline ? newline : end) - line);
    fprintf(trace_file, "%10.3f %.*s\n", ms, size, line);
    now |= !strncmp(line, "[gpu]", 5) || !strncmp(line, "err:", 4) || !strncmp(line, "warn:", 5);
    line = next;
  }
  if (now)
    fflush(trace_file);
}

static void *
trace_flusher(void *unused) {
  (void)unused;
  pthread_setname_np("mullion-trace-flush");
  for (;;) {
    sleep(1);
    pthread_mutex_lock(&trace_lock);
    fflush(trace_file);
    pthread_mutex_unlock(&trace_lock);
  }
  return NULL;
}

// `memory`: every 5 s, the process's memory footprint and the system's swap and paging, as a game that runs out of
// memory or starts paging shows it
static void *
trace_memory_sampler(void *unused) {
  (void)unused;
  pthread_setname_np("mullion-trace-memory");
  uint64_t pageouts = 0, swapouts = 0;
  for (;;) {
    task_vm_info_data_t task;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    vm_statistics64_data_t vm;
    struct xsw_usage swap = {0};
    size_t swap_size = sizeof(swap);
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&task, &count) == KERN_SUCCESS &&
        get_vm_statistics(&vm)) {
      sysctlbyname("vm.swapusage", &swap, &swap_size, NULL, 0);
      uint64_t page = vm_kernel_page_size;
      char line[256];
      int length = snprintf(line, sizeof(line),
                            "[memory] sampler: process footprint %llu MB (peak %llu MB); system: swap used %llu MB, "
                            "compressed %llu MB, free %llu MB, %llu pageouts and %llu swapouts in the last 5 s",
                            task.phys_footprint >> 20, task.ledger_phys_footprint_peak >> 20, swap.xsu_used >> 20,
                            (vm.compressor_page_count * page) >> 20, (vm.free_count * page) >> 20,
                            pageouts ? vm.pageouts - pageouts : 0, swapouts ? vm.swapouts - swapouts : 0);
      pageouts = vm.pageouts;
      swapouts = vm.swapouts;
      pthread_mutex_lock(&trace_lock);
      trace_lines(line, length);
      fflush(trace_file);
      pthread_mutex_unlock(&trace_lock);
    }
    sleep(5);
  }
  return NULL;
}

bool
unix_WMTTraceWrite(
    const char *directory_str, const char *lines, uint64_t length, bool enable_encoder_errors, bool memory_samples
) {
  @autoreleasepool {
    static bool opened;
    pthread_mutex_lock(&trace_lock);
    if (!opened) {
      opened = true;
      trace_started = mach_absolute_time();
      NSString *directory = directory_str ? [NSString stringWithUTF8String:directory_str] : nil;
      // an empty directory would rotate files in the game's working directory
      bool valid = directory.length != 0;
      if (valid) {
        NSFileManager *files = [NSFileManager defaultManager];
        [files createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:nil];
        NSString *path = [directory stringByAppendingPathComponent:@"mullion.log"];
        NSString *previous = [directory stringByAppendingPathComponent:@"mullion.prev.log"];
        [files removeItemAtPath:previous error:nil];
        [files moveItemAtPath:path toPath:previous error:nil];
        trace_file = fopen(path.fileSystemRepresentation, "w");
      }
      if (!trace_file)
        fprintf(stderr, "mullion: trace log in '%s': %s\n", directory_str ? directory_str : "",
                strerror(valid ? errno : EINVAL));
      else {
        NSString *date = [NSDateFormatter localizedStringFromDate:[NSDate date]
                                                        dateStyle:NSDateFormatterShortStyle
                                                        timeStyle:NSDateFormatterMediumStyle];
        fprintf(trace_file, "Mullion trace %s, process %d\n", date.UTF8String, getpid());
        fflush(trace_file);
        pthread_t flusher;
        if (!pthread_create(&flusher, NULL, trace_flusher, NULL))
          pthread_detach(flusher);
        if (memory_samples) {
          pthread_t sampler;
          if (!pthread_create(&sampler, NULL, trace_memory_sampler, NULL))
            pthread_detach(sampler);
        }
      }
    }
    if (enable_encoder_errors)
      __atomic_store_n(&encoder_errors, true, __ATOMIC_RELAXED);
    if (trace_file && lines)
      trace_lines(lines, length);
    bool ret = trace_file != NULL;
    pthread_mutex_unlock(&trace_lock);
    return ret;
  }
}

static int
flight_order(const void *a, const void *b) {
  uint64_t x = ((const struct WMTFlightEntry *)a)->time, y = ((const struct WMTFlightEntry *)b)->time;
  return (x > y) - (x < y);
}

NTSTATUS
_WMTFlightWrite(void *obj) {
  @autoreleasepool {
    struct unixcall_wmtflight_write *params = obj;
    static bool written;
    struct WMTFlightEntry *entries = (struct WMTFlightEntry *)(uintptr_t)params->records;
    const char *given = (const char *)(uintptr_t)params->directory;
    NSString *directory = (given && *given) ? [NSString stringWithUTF8String:given]
                                            : [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs/Mullion"];
    if (!directory) {
      fprintf(stderr, "mullion: flight record: invalid directory path\n");
      return STATUS_SUCCESS;
    }
    [[NSFileManager defaultManager] createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil
                                                    error:nil];
    NSString *path = [directory
        stringByAppendingPathComponent:[NSString stringWithFormat:@"%s.flight",
                                                                  (const char *)(uintptr_t)params->executable]];
    FILE *file = fopen(path.fileSystemRepresentation, written ? "a" : "w");
    if (!file) {
      perror("mullion: flight record");
      return STATUS_SUCCESS;
    }
    written = true;
    // stable: records a counter tick apart keep their thread's order, and the order the rings were read in otherwise
    if (mergesort(entries, params->count, sizeof(*entries), flight_order))
      perror("mullion: flight record order");
    // a dump at the recorder's start has no time to scale its counter by: its records show in ticks
    double frequency = params->frequency ? params->frequency : 1000;
    const char *reason = (const char *)(uintptr_t)params->reason;
    fprintf(file, "== %s, process %d, %llu records (%llu overwritten, %llu lost), times in ms before the dump\n",
            reason, getpid(), params->count, params->overwritten, params->lost);
    for (uint64_t i = 0; i < params->count; i++) {
      struct WMTFlightEntry *entry = &entries[i];
      fprintf(file, "%12.3f %6u ", ((double)params->now - (double)entry->time) * 1000 / frequency, entry->thread);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
      fprintf(file, (const char *)entry->site.ptr, entry->args[0], entry->args[1], entry->args[2], entry->args[3]);
#pragma clang diagnostic pop
      fputc('\n', file);
    }
    fclose(file);
    fprintf(stderr, "mullion: flight record of %s in %s\n", reason, path.fileSystemRepresentation);
    return STATUS_SUCCESS;
  }
}

uint64_t
unix_WMTGPUStatistics(obj_handle_t device, char *buffer, uint64_t size) {
  io_service_t entry = IOServiceGetMatchingService(
      kIOMainPortDefault, IORegistryEntryIDMatching([(id<MTLDevice>)device registryID])
  );
  NSDictionary *statistics =
      entry ? (NSDictionary *)IORegistryEntryCreateCFProperty(entry, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0)
            : nil;
  NSMutableString *text = [[NSMutableString alloc] init];
  for (NSString *name in statistics)
    if ([statistics[name] isKindOfClass:[NSNumber class]])
      [text appendFormat:@"\t%@=%lld", name, [statistics[name] longLongValue]];
  uint64_t ret = strlen(text.UTF8String);
  if (buffer && size >= ret)
    memcpy(buffer, text.UTF8String, ret);
  [text release];
  [statistics release];
  if (entry)
    IOObjectRelease(entry);
  return ret;
}


uint64_t
unix_DispatchData_getBytes(obj_handle_t data_handle, void *buffer, uint64_t size) {
  dispatch_data_t data = (dispatch_data_t)data_handle;
  uint64_t ret = dispatch_data_get_size(data);
  if (buffer && size >= ret) {
    const void *bytes;
    size_t length;
    dispatch_data_t flat = dispatch_data_create_map(data, &bytes, &length);
    memcpy(buffer, bytes, length);
    dispatch_release(flat);
  }
  return ret;
}
