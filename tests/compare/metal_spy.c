// what a process asks of Metal, seen from inside it the same way whichever Direct3D implementation it runs:
// tests/compare/compare.py loads this with DYLD_INSERT_LIBRARIES into both sides of a case. for each commit of
// command buffers it appends a line to the file COMPARE_METAL_LOG names: the process, the Metal version, how many
// buffers, the GPU's start and end of their work in seconds, whether Metal reported an error, the bytes the device had
// allocated for the process when the work ended (MTLDevice currentAllocatedSize), how many encoders the process
// ended since the line before, and, counted from the start, the pipelines, libraries, buffers, textures and heaps it
// made and the time pipelines and libraries took to make (a call's, or from the call to its completion handler for
// one that compiles in the background); a last line, at exit, has the counts alone. it observes; it changes no call's arguments or results, and adds only a completion
// handler or a commit's feedback handler
#import <Metal/Metal.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include <unistd.h>

static int log_fd = -1;
// what the device and Metal 4's compiler made: counts, and the nanoseconds pipelines and libraries took
enum { pipelines, libraries, buffers, textures, heaps, kinds };
static const char *const kind_names[kinds] = {"pipelines", "libraries", "buffers", "textures", "heaps"};
static unsigned long made_count[kinds], made_ns[kinds];
// the command buffer and queue classes are the driver's own, known once there is a device: the first a process makes
static id<MTLDevice> first_device;
static unsigned long ended;

static int
made_counts(char *text, size_t size) {
  int n = 0;
  for (int k = 0; k < kinds && n >= 0 && (size_t)n < size; k++)
    n += snprintf(text + n, size - n, ",\"made_%s\":%lu,\"made_%s_ns\":%lu", kind_names[k],
                  __atomic_load_n(&made_count[k], __ATOMIC_RELAXED), kind_names[k],
                  __atomic_load_n(&made_ns[k], __ATOMIC_RELAXED));
  return n;
}

static void
record(const char *metal, unsigned long count, double start, double end, int failed) {
  char text[512], counts[320];
  made_counts(counts, sizeof(counts));
  int n = snprintf(text, sizeof(text),
                   "{\"pid\":%d,\"metal\":\"%s\",\"buffers\":%lu,\"gpu_start\":%.9f,\"gpu_end\":%.9f,\"error\":%d,"
                   "\"allocated\":%lu,\"encoders\":%lu%s}\n",
                   getpid(), metal, count, start, end, failed, (unsigned long)first_device.currentAllocatedSize,
                   __atomic_exchange_n(&ended, 0, __ATOMIC_RELAXED), counts);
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

// encoders are counted as they end, which each does once, whatever made it: a call that makes one may make it through
// another (computeCommandEncoder through computeCommandEncoderWithDispatchType:). the calls that make them only show
// the driver's encoder classes, whose endEncoding is then counted. each Method is changed once, the one a class
// resolves the selector to, and a call finds its original from the receiver's class up: a subclass's own method that
// calls its superclass's reaches the original that superclass resolves to
enum { most = 160 };
static struct {
  Method method;
  IMP original;
} changed[most];
static int changed_count;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static IMP
original(id self, SEL cmd) {
  int count = __atomic_load_n(&changed_count, __ATOMIC_ACQUIRE);
  for (Class class = object_getClass(self); class; class = class_getSuperclass(class)) {
    Method method = class_getInstanceMethod(class, cmd);
    for (int i = 0; i < count; i++)
      if (changed[i].method == method)
        return changed[i].original;
  }
  abort();
}

static void
change(Class class, SEL sel, IMP spy) {
  pthread_mutex_lock(&lock);
  Method method = class_getInstanceMethod(class, sel);
  if (method && method_getImplementation(method) != spy && changed_count < most) {
    changed[changed_count].method = method;
    changed[changed_count].original = method_setImplementation(method, spy);
    __atomic_store_n(&changed_count, changed_count + 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&lock);
}

static void
spy_end(id self, SEL cmd) {
  __atomic_add_fetch(&ended, 1, __ATOMIC_RELAXED);
  ((void (*)(id, SEL))original(self, cmd))(self, cmd);
}

static id
made(id encoder) {
  if (encoder)
    change(object_getClass(encoder), @selector(endEncoding), (IMP)spy_end);
  return encoder;
}

static id
spy_make(id self, SEL cmd) {
  return made(((id(*)(id, SEL))original(self, cmd))(self, cmd));
}
static id
spy_make_with(id self, SEL cmd, id descriptor) {
  return made(((id(*)(id, SEL, id))original(self, cmd))(self, cmd, descriptor));
}
static id
spy_make_typed(id self, SEL cmd, NSUInteger type) {
  return made(((id(*)(id, SEL, NSUInteger))original(self, cmd))(self, cmd, type));
}
static id
spy_make_with_options(id self, SEL cmd, id descriptor, NSUInteger options) {
  return made(((id(*)(id, SEL, id, NSUInteger))original(self, cmd))(self, cmd, descriptor, options));
}

static unsigned long
now_ns(void) {
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static int
kind_of(SEL cmd) {
  const char *name = sel_getName(cmd);
  if (strstr(name, "PipelineState"))
    return pipelines;
  if (strstr(name, "Library"))
    return libraries;
  if (!strncmp(name, "newBuffer", 9))
    return buffers;
  if (strstr(name, "Texture"))
    return textures;
  return heaps;
}

static void
tally(int kind, unsigned long ns) {
  __atomic_add_fetch(&made_count[kind], 1, __ATOMIC_RELAXED);
  __atomic_add_fetch(&made_ns[kind], ns, __ATOMIC_RELAXED);
}

// every call watched here takes at most four arguments after its selector, each an object, an integer or a pointer:
// on x86_64 and arm64 all travel in integer registers, so one forwarder of four passes each call through unchanged
typedef void *(*Forward)(id, SEL, void *, void *, void *, void *);

static void *
spy_new(id self, SEL cmd, void *a, void *b, void *c, void *d) {
  unsigned long start = now_ns();
  void *made_object = ((Forward)original(self, cmd))(self, cmd, a, b, c, d);
  tally(kind_of(cmd), now_ns() - start);
  return made_object;
}

// a call that compiles in the background ends with its completion handler, which is wrapped to note the time when it
// is called; the handler gets what it would have, and is called once, as Metal calls it
static void *
spy_new_later(id self, SEL cmd, void *a, void *b, void *c, void *d) {
  void *args[4] = {a, b, c, d};
  int at = -1;
  for (const char *p = sel_getName(cmd); *p; p++)
    at += *p == ':';
  unsigned long start = now_ns();
  int kind = kind_of(cmd);
  typedef void (^Handler)(void *, void *, void *);
  Handler handler = (Handler)args[at];
  if (handler) {
    Handler kept = [handler copy];
    args[at] = ^(void *x, void *y, void *z) {
      tally(kind, now_ns() - start);
      kept(x, y, z);
      [kept release];
    };
  }
  return ((Forward)original(self, cmd))(self, cmd, args[0], args[1], args[2], args[3]);
}

// the calls of MTLDevice.h and MTL4Compiler.h that make a pipeline, library, buffer, texture or heap
static void
watch_new(Class class) {
  static const char *const calls[] = {
      "newHeapWithDescriptor:",
      "newBufferWithLength:options:",
      "newBufferWithBytes:length:options:",
      "newBufferWithBytesNoCopy:length:options:deallocator:",
      "newBufferWithLength:options:placementSparsePageSize:",
      "newTextureWithDescriptor:",
      "newTextureWithDescriptor:iosurface:plane:",
      "newSharedTextureWithDescriptor:",
      "newLibraryWithURL:error:",
      "newLibraryWithData:error:",
      "newLibraryWithSource:options:error:",
      "newLibraryWithSource:options:completionHandler:",
      "newLibraryWithStitchedDescriptor:error:",
      "newLibraryWithStitchedDescriptor:completionHandler:",
      "newLibraryWithDescriptor:error:",
      "newLibraryWithDescriptor:completionHandler:",
      "newRenderPipelineStateWithDescriptor:error:",
      "newRenderPipelineStateWithDescriptor:options:reflection:error:",
      "newRenderPipelineStateWithDescriptor:completionHandler:",
      "newRenderPipelineStateWithDescriptor:options:completionHandler:",
      "newComputePipelineStateWithFunction:error:",
      "newComputePipelineStateWithFunction:options:reflection:error:",
      "newComputePipelineStateWithFunction:completionHandler:",
      "newComputePipelineStateWithFunction:options:completionHandler:",
      "newComputePipelineStateWithDescriptor:options:reflection:error:",
      "newComputePipelineStateWithDescriptor:options:completionHandler:",
      "newRenderPipelineStateWithTileDescriptor:options:reflection:error:",
      "newRenderPipelineStateWithTileDescriptor:options:completionHandler:",
      "newRenderPipelineStateWithMeshDescriptor:options:reflection:error:",
      "newRenderPipelineStateWithMeshDescriptor:options:completionHandler:",
      "newComputePipelineStateWithDescriptor:compilerTaskOptions:error:",
      "newComputePipelineStateWithDescriptor:dynamicLinkingDescriptor:compilerTaskOptions:error:",
      "newRenderPipelineStateWithDescriptor:compilerTaskOptions:error:",
      "newRenderPipelineStateWithDescriptor:dynamicLinkingDescriptor:compilerTaskOptions:error:",
      "newRenderPipelineStateBySpecializationWithDescriptor:pipeline:error:",
      "newComputePipelineStateWithDescriptor:compilerTaskOptions:completionHandler:",
      "newComputePipelineStateWithDescriptor:dynamicLinkingDescriptor:compilerTaskOptions:completionHandler:",
      "newRenderPipelineStateWithDescriptor:compilerTaskOptions:completionHandler:",
      "newRenderPipelineStateWithDescriptor:dynamicLinkingDescriptor:compilerTaskOptions:completionHandler:",
      "newRenderPipelineStateBySpecializationWithDescriptor:pipeline:completionHandler:",
  };
  for (unsigned i = 0; i < sizeof(calls) / sizeof(*calls); i++)
    change(class, sel_registerName(calls[i]),
           strstr(calls[i], "completionHandler:") ? (IMP)spy_new_later : (IMP)spy_new);
}

static void
at_exit(void) {
  char text[400], counts[320];
  made_counts(counts, sizeof(counts));
  int n = snprintf(text, sizeof(text), "{\"pid\":%d,\"metal\":\"exit\"%s}\n", getpid(), counts);
  if (n > 0 && n < (int)sizeof(text))
    write(log_fd, text, n);
}

// the calls of Metal 3's and Metal 4's command buffers that make an encoder (MTLCommandBuffer.h, MTL4CommandBuffer.h)
static void
watch_makers(Class class) {
  static const struct {
    const char *name;
    IMP spy;
  } calls[] = {
      {"blitCommandEncoder", (IMP)spy_make},
      {"computeCommandEncoder", (IMP)spy_make},
      {"resourceStateCommandEncoder", (IMP)spy_make},
      {"accelerationStructureCommandEncoder", (IMP)spy_make},
      {"machineLearningCommandEncoder", (IMP)spy_make},
      {"renderCommandEncoderWithDescriptor:", (IMP)spy_make_with},
      {"computeCommandEncoderWithDescriptor:", (IMP)spy_make_with},
      {"blitCommandEncoderWithDescriptor:", (IMP)spy_make_with},
      {"parallelRenderCommandEncoderWithDescriptor:", (IMP)spy_make_with},
      {"resourceStateCommandEncoderWithDescriptor:", (IMP)spy_make_with},
      {"accelerationStructureCommandEncoderWithDescriptor:", (IMP)spy_make_with},
      {"computeCommandEncoderWithDispatchType:", (IMP)spy_make_typed},
      {"renderCommandEncoderWithDescriptor:options:", (IMP)spy_make_with_options},
  };
  for (unsigned i = 0; i < sizeof(calls) / sizeof(*calls); i++)
    change(class, sel_registerName(calls[i].name), calls[i].spy);
}

static void
prepare(void) {
  const char *path = getenv("COMPARE_METAL_LOG");
  if (!path || !first_device || (log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644)) < 0)
    return;
  watch_new([first_device class]);
  atexit(at_exit);
  id<MTLCommandQueue> queue = [first_device newCommandQueue];
  Class buffer3 = [[queue commandBuffer] class];
  commit3 = swap(buffer3, @selector(commit), (IMP)spy_commit3);
  watch_makers(buffer3);
  [queue release];
  if (@available(macOS 26.0, *)) {
    if ([first_device respondsToSelector:@selector(newMTL4CommandQueue)]) {
      id<MTL4CommandQueue> queue4 = [first_device newMTL4CommandQueue];
      Class class = [queue4 class];
      commit4_options = swap(class, @selector(commit:count:options:), (IMP)spy_commit4_options);
      if (commit4_options)
        commit4 = swap(class, @selector(commit:count:), (IMP)spy_commit4);
      [queue4 release];
      id<MTL4CommandBuffer> buffer4 = [first_device newCommandBuffer];
      watch_makers([buffer4 class]);
      [buffer4 release];
      MTL4CompilerDescriptor *descriptor = [[MTL4CompilerDescriptor alloc] init];
      id<MTL4Compiler> compiler = [first_device newCompilerWithDescriptor:descriptor error:nil];
      if (compiler)
        watch_new([compiler class]);
      [compiler release];
      [descriptor release];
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
