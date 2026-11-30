// what a process asks of Metal, seen from inside it the same way whichever Direct3D implementation it runs:
// tests/compare/compare.py loads this with DYLD_INSERT_LIBRARIES into both sides of a case. for each commit of
// command buffers it appends a line to the file COMPARE_METAL_LOG names: the process, the Metal version, how many
// buffers, the GPU's start and end of their work in seconds, and whether Metal reported an error. it observes; it
// changes no call's arguments or results, and adds only a completion handler or a commit's feedback handler
#import <Metal/Metal.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int log_fd = -1;

static void
record(const char *metal, unsigned long count, double start, double end, int failed) {
  char text[160];
  int n = snprintf(text, sizeof(text),
                   "{\"pid\":%d,\"metal\":\"%s\",\"buffers\":%lu,\"gpu_start\":%.9f,\"gpu_end\":%.9f,\"error\":%d}\n",
                   getpid(), metal, count, start, end, failed);
  // one write of a whole line to a file opened to append: lines from several threads never interleave
  if (n > 0 && n < (int)sizeof(text))
    write(log_fd, text, n);
}

static IMP commit3, commit4, commit4_options;

static void
spy_commit3(id self, SEL cmd) {
  [(id<MTLCommandBuffer>)self addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
    record("3", 1, buffer.GPUStartTime, buffer.GPUEndTime, buffer.status == MTLCommandBufferStatusError);
  }];
  ((void (*)(id, SEL))commit3)(self, cmd);
}

API_AVAILABLE(macos(26.0)) static void
observe(MTL4CommitOptions *options, unsigned long count) {
  [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
    record("4", count, feedback.GPUStartTime, feedback.GPUEndTime, feedback.error != nil);
  }];
}

API_AVAILABLE(macos(26.0)) static void
spy_commit4_options(id self, SEL cmd, id<MTL4CommandBuffer> const *buffers, NSUInteger count, MTL4CommitOptions *options) {
  observe(options, count);
  ((void (*)(id, SEL, id<MTL4CommandBuffer> const *, NSUInteger, MTL4CommitOptions *))commit4_options)(self, cmd, buffers, count, options);
}

// a commit without options becomes the same commit with options that carry only the feedback handler
API_AVAILABLE(macos(26.0)) static void
spy_commit4(id self, SEL cmd, id<MTL4CommandBuffer> const *buffers, NSUInteger count) {
  MTL4CommitOptions *options = [[MTL4CommitOptions alloc] init];
  observe(options, count);
  ((void (*)(id, SEL, id<MTL4CommandBuffer> const *, NSUInteger, MTL4CommitOptions *))commit4_options)(
      self, @selector(commit:count:options:), buffers, count, options);
  [options release];
}

static IMP
swap(Class class, SEL sel, IMP spy) {
  Method method = class_getInstanceMethod(class, sel);
  return method ? method_setImplementation(method, spy) : NULL;
}

// the command buffer and queue classes are the driver's own, known once there is a device: the first a process makes
static id<MTLDevice> first_device;
static void
prepare(void) {
  const char *path = getenv("COMPARE_METAL_LOG");
  if (!path || !first_device || (log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644)) < 0)
    return;
  id<MTLCommandQueue> queue = [first_device newCommandQueue];
  commit3 = swap([[queue commandBuffer] class], @selector(commit), (IMP)spy_commit3);
  [queue release];
  if (@available(macOS 26.0, *)) {
    if ([first_device respondsToSelector:@selector(newMTL4CommandQueue)]) {
      id<MTL4CommandQueue> queue4 = [first_device newMTL4CommandQueue];
      Class class = [queue4 class];
      commit4_options = swap(class, @selector(commit:count:options:), (IMP)spy_commit4_options);
      if (commit4_options)
        commit4 = swap(class, @selector(commit:count:), (IMP)spy_commit4);
      [queue4 release];
    }
  }
}

static id<MTLDevice>
spy_create_device(void) {
  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  // the thread that names the first device prepares, once
  if (device && __sync_bool_compare_and_swap(&first_device, nil, device))
    prepare();
  return device;
}

static NSArray<id<MTLDevice>> *
spy_copy_devices(void) {
  NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
  if (devices.count && __sync_bool_compare_and_swap(&first_device, nil, devices[0]))
    prepare();
  return devices;
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
  const void *spy, *original;
} interposed[] = {
    {(const void *)spy_create_device, (const void *)MTLCreateSystemDefaultDevice},
    {(const void *)spy_copy_devices, (const void *)MTLCopyAllDevices},
};
