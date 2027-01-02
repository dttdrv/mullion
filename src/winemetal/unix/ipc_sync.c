#include <bootstrap.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_port.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#import <CoreFoundation/CFRunLoop.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "objc/objc-runtime.h"
#include "bridge_internal.h"

@protocol MTLDeviceSharedEventSPI <MTLDevice>
- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)machPort;
@end


// the caller checks the value again on early return, including memory pressure and interrupted waits.
void
unix_WMTWaitForCPUValue(const void *address, uint64_t value) {
  if (os_sync_wait_on_address((void *)address, value, sizeof(value), OS_SYNC_WAIT_ON_ADDRESS_NONE) < 0 &&
      errno != EINTR && errno != EFAULT && errno != ENOMEM)
    perror("mullion: os_sync_wait_on_address");
}

void
unix_WMTWakeCPUWaiters(const void *address) {
  if (os_sync_wake_by_address_all((void *)address, sizeof(uint64_t), OS_SYNC_WAKE_BY_ADDRESS_NONE) < 0 &&
      errno != ENOENT)
    perror("mullion: os_sync_wake_by_address_all");
}


#ifndef MULLION_NATIVE

typedef struct {
  _Atomic(CFRunLoopRef) runloop_ref;
  MTLSharedEventListener *shared_listener;
  pthread_mutex_t mutex;
  bool stopped;
  // the listener's thread and each notification Metal holds: the last of them frees the listener
  _Atomic(uint32_t) references;
  // the handles of their own that notifications set, until they have set them: the listener's thread closes those
  // left when it stops, as no notification sets an event after that. under `mutex`
  void **referenced;
  uint32_t referenced_count, referenced_capacity;
} *shared_event_listener_t;

static void
shared_event_listener_release(shared_event_listener_t q) {
  if (atomic_fetch_sub_explicit(&q->references, 1, memory_order_acq_rel) != 1)
    return;
  [q->shared_listener release];
  pthread_mutex_destroy(&q->mutex);
  free(q);
}

// a notification's hold on its listener. Metal releases it with the notification's block, once the event has run the
// block or goes away without having reached its value, which can be long after the listener was destroyed: the
// devices a shared event was shared with signal it as before
@interface WMTListenerHold : NSObject {
@public
  shared_event_listener_t listener;
}
@end

@implementation WMTListenerHold
- (void)dealloc {
  shared_event_listener_release(listener);
  [super dealloc];
}
@end

extern NTSTATUS NtSetEvent(void *handle, void *prev_state);
extern NTSTATUS NtDuplicateObject(
    void *source_process, void *source, void *dest_process, void **dest, uint32_t access, uint32_t attributes,
    uint32_t options
);
extern NTSTATUS NtClose(void *handle);

// a handle of a notification's own joins the listener's; false when there is no room for it
static bool
shared_event_listener_keep(shared_event_listener_t q, void *handle) {
  pthread_mutex_lock(&q->mutex);
  if (q->referenced_count == q->referenced_capacity) {
    uint32_t capacity = q->referenced_capacity ? 2 * q->referenced_capacity : 16;
    void **referenced = realloc(q->referenced, capacity * sizeof(*referenced));
    if (!referenced) {
      pthread_mutex_unlock(&q->mutex);
      return false;
    }
    q->referenced = referenced;
    q->referenced_capacity = capacity;
  }
  q->referenced[q->referenced_count++] = handle;
  pthread_mutex_unlock(&q->mutex);
  return true;
}

// the notification that sets a handle of its own takes it back from the listener; false when the listener has closed
// it
static bool
shared_event_listener_take(shared_event_listener_t q, void *handle) {
  bool kept = false;
  pthread_mutex_lock(&q->mutex);
  for (uint32_t i = 0; i < q->referenced_count; i++)
    if (q->referenced[i] == handle) {
      q->referenced[i] = q->referenced[--q->referenced_count];
      kept = true;
      break;
    }
  pthread_mutex_unlock(&q->mutex);
  return kept;
}

void
unix_MTLSharedEvent_setWin32EventAtValue(
    obj_handle_t event, obj_handle_t shared_event_listener, void *nt_event_handle, uint64_t at_value, bool reference
) {
  shared_event_listener_t q = (shared_event_listener_t)shared_event_listener;
  // a caller's handle may be closed, and its value given to another object, before the event has the value: the
  // notification sets the event object through a handle of its own (DUPLICATE_SAME_ACCESS, in this process), which
  // it closes once it has. both run on Wine threads: this one and the listener's runloop. a notification Metal drops,
  // as it does when the event goes, or that comes after the listener stopped, leaves its handle to the listener's
  // thread. a handle that names no object has nothing to set
  void *process = (void *)~(uintptr_t)0;
  if (reference && NtDuplicateObject(process, nt_event_handle, process, &nt_event_handle, 0, 0, 2))
    return;
  if (reference && !shared_event_listener_keep(q, nt_event_handle)) {
    NtClose(nt_event_handle);
    return;
  }
  WMTListenerHold *hold = [[WMTListenerHold alloc] init];
  atomic_fetch_add_explicit(&q->references, 1, memory_order_relaxed);
  hold->listener = q;
  [(id<MTLSharedEvent>)event
      notifyListener:q->shared_listener
             atValue:at_value
               block:^(id<MTLSharedEvent> _e, uint64_t _v) {
                 shared_event_listener_t q = hold->listener;
                 // the runloop is set once its thread has started, and lives until the listener is stopped: a
                 // stopped listener sets nothing more
                 for (;;) {
                   pthread_mutex_lock(&q->mutex);
                   CFRunLoopRef runloop = atomic_load_explicit(&q->runloop_ref, memory_order_acquire);
                   bool stopped = q->stopped;
                   if (runloop && !stopped) {
                     CFRunLoopPerformBlock(runloop, kCFRunLoopCommonModes, ^{
                       if (reference && !shared_event_listener_take(q, nt_event_handle))
                         return;
                       NtSetEvent(nt_event_handle, NULL);
                       if (reference)
                         NtClose(nt_event_handle);
                     });
                     CFRunLoopWakeUp(runloop);
                   }
                   pthread_mutex_unlock(&q->mutex);
                   if (runloop || stopped)
                     break;
                   __asm__ __volatile__("yield");
                 }
               }];
  [hold release];
}

void
unix_SharedEventListener_start(obj_handle_t shared_event_listener) {
  shared_event_listener_t q = (shared_event_listener_t)shared_event_listener;
  if (q) {
    CFRunLoopRef runloop = CFRunLoopGetCurrent();
    /* Add a dummy source so the runloop stays running */
    CFRunLoopSourceContext source_context = {0};
    CFRunLoopSourceRef source = CFRunLoopSourceCreate(NULL, 0, &source_context);
    CFRunLoopAddSource(runloop, source, kCFRunLoopCommonModes);
    pthread_mutex_lock(&q->mutex);
    atomic_store_explicit(&q->runloop_ref, runloop, memory_order_release);
    bool stopped = q->stopped;
    pthread_mutex_unlock(&q->mutex);
    if (!stopped)
      CFRunLoopRun();
    pthread_mutex_lock(&q->mutex);
    for (uint32_t i = 0; i < q->referenced_count; i++)
      NtClose(q->referenced[i]);
    free(q->referenced);
    q->referenced = NULL;
    q->referenced_count = q->referenced_capacity = 0;
    pthread_mutex_unlock(&q->mutex);
    CFRunLoopRemoveSource(runloop, source, kCFRunLoopCommonModes);
    CFRelease(source);
    shared_event_listener_release(q);
  }
}

obj_handle_t
unix_SharedEventListener_create(void) {
  shared_event_listener_t q = malloc(sizeof(*q));
  if (q) {
    q->runloop_ref = NULL;
    q->shared_listener = [[MTLSharedEventListener alloc] init];
    if (!q->shared_listener) {
      free(q);
      return NULL_OBJECT_HANDLE;
    }
    q->mutex = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    q->stopped = false;
    q->references = 1;
    q->referenced = NULL;
    q->referenced_count = q->referenced_capacity = 0;
  }
  return (obj_handle_t)q;
}

void
unix_SharedEventListener_destroy(obj_handle_t shared_event_listener) {
  shared_event_listener_t q = (shared_event_listener_t)shared_event_listener;
  if (q) {
    pthread_mutex_lock(&q->mutex);
    q->stopped = true;
    CFRunLoopRef runloop = atomic_load_explicit(&q->runloop_ref, memory_order_acquire);
    if (runloop) {
      CFRunLoopPerformBlock(runloop, kCFRunLoopCommonModes, ^{
        CFRunLoopStop(runloop);
      });
      CFRunLoopWakeUp(runloop);
    }
    pthread_mutex_unlock(&q->mutex);
  }
}

#else
void
unix_MTLSharedEvent_setWin32EventAtValue(
    obj_handle_t event, obj_handle_t shared_event_listener, void *nt_event_handle, uint64_t at_value, bool reference
) {}

void
unix_SharedEventListener_start(obj_handle_t shared_event_listener) {}

obj_handle_t
unix_SharedEventListener_create(void) {
  return NULL_OBJECT_HANDLE;
}

void
unix_SharedEventListener_destroy(obj_handle_t shared_event_listener) {}

#endif


bool
get_vm_statistics(vm_statistics64_data_t *stats) {
  mach_port_t host = mach_host_self();
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  kern_return_t result = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)stats, &count);
  mach_port_deallocate(mach_task_self(), host);
  return result == KERN_SUCCESS;
}

void
unix_WMTGetMemoryState(uint64_t *pressure, uint64_t *available) {
  int level = 1;
  size_t size = sizeof(level);
  if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &size, NULL, 0))
    level = 1;
  if (pressure)
    *pressure = level;
  vm_statistics64_data_t stats;
  if (available) {
    *available = 0;
    if (get_vm_statistics(&stats))
      // vm_statistics64 already includes speculative pages in free_count
      *available =
          ((uint64_t)stats.free_count + stats.inactive_count + stats.purgeable_count) * vm_kernel_page_size;
  }
}

bool
unix_WMTSetThreadQoS(uint32_t level) {
  static const qos_class_t classes[] = {QOS_CLASS_BACKGROUND, QOS_CLASS_UTILITY, QOS_CLASS_USER_INITIATED,
                                        QOS_CLASS_USER_INTERACTIVE};
  return level < 4 && pthread_set_qos_class_self_np(classes[level], 0) == 0;
}

void
unix_WMTGetOSVersion(uint64_t *major, uint64_t *minor, uint64_t *patch) {
  static NSOperatingSystemVersion version;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    version = [NSProcessInfo processInfo].operatingSystemVersion;
  });
  if (major)
    *major = version.majorVersion;
  if (minor)
    *minor = version.minorVersion;
  if (patch)
    *patch = version.patchVersion;
}


@interface MTLSharedTextureHandle ()

- (MTLSharedTextureHandle *)initWithMachPort:(mach_port_t)port;
- (mach_port_t)createMachPort;

@end

obj_handle_t
unix_MTLDevice_newSharedTexture(obj_handle_t device_handle, struct WMTTextureInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    id<MTLTexture> ret;
    if (info->mach_port) {
      MTLSharedTextureHandle *handle = [[MTLSharedTextureHandle alloc] initWithMachPort:info->mach_port];
      ret = [device newSharedTextureWithHandle:handle];
      extract_texture_descriptor(ret, info);
      info->gpu_resource_id = [ret gpuResourceID]._impl;
      [handle release];
    } else {
      MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
      fill_texture_descriptor(desc, info);
      ret = [device newSharedTextureWithDescriptor:desc];
      MTLSharedTextureHandle *handle = [ret newSharedTextureHandle];
      info->gpu_resource_id = [ret gpuResourceID]._impl;
      info->mach_port = [handle createMachPort]; // implicitly add ref to underlying IOSurface
      [handle release];
      [desc release];
    }
    return (obj_handle_t)ret;
  }
}

/* Private API to register a mach port with the bootstrap server */
extern kern_return_t bootstrap_register2(mach_port_t bp, name_t service_name, mach_port_t sp, int flags);

/* A shared object's name. launchd keeps a name until the receive right of the port registered under it dies, and a
 * process cannot remove its own name (bootstrap_register2 of MACH_PORT_NULL fails), so the object's port is not
 * registered: its receive right lives in the GPU driver and never dies. The name holds a receive right of this
 * process's own instead, which answers each request sent to it with a copy of the object's port, and is destroyed
 * when the last object of this process made from that port goes; launchd then drops the name. An open after that, or
 * after this process exits, fails, where Windows keeps the object while any NT handle to it is open. */
struct shared_name {
  struct shared_name *next;
  char name[128];
  mach_port_t receive; /* registered under the name */
  mach_port_t port;    /* a send right to the object's port, handed out */
  uint32_t objects;    /* objects of this process that keep the name, under shared_names_lock */
  dispatch_source_t source;
};

/* the request an opener sends to the name's port, a bare header, and the answer it gets on its reply port */
enum { shared_name_request = 0x4d4c534e, shared_name_reply_id = shared_name_request + 100 };
struct shared_name_reply {
  mach_msg_header_t header;
  mach_msg_body_t body;
  mach_msg_port_descriptor_t port;
};

static pthread_mutex_t shared_names_lock = PTHREAD_MUTEX_INITIALIZER;
static struct shared_name *shared_names;

static struct shared_name *
shared_name_find(const char *name) {
  for (struct shared_name *entry = shared_names; entry; entry = entry->next)
    if (!strcmp(entry->name, name))
      return entry;
  return NULL;
}

static void
shared_name_release(struct shared_name *entry) {
  pthread_mutex_lock(&shared_names_lock);
  bool last = !--entry->objects;
  if (last)
    for (struct shared_name **link = &shared_names; *link; link = &(*link)->next)
      if (*link == entry) {
        *link = entry->next;
        break;
      }
  pthread_mutex_unlock(&shared_names_lock);
  if (!last)
    return;
  /* the cancel handler runs after the last request handler, destroys the receive right and frees entry, which it can
   * do before dispatch_source_cancel returns */
  dispatch_source_t source = entry->source;
  dispatch_source_cancel(source);
  dispatch_release(source);
}

/* attached to each object that keeps a name: the name goes with the last of them */
@interface WMTSharedNameKeeper : NSObject {
@public
  struct shared_name *entry;
}
@end

@implementation WMTSharedNameKeeper
- (void)dealloc {
  shared_name_release(entry);
  [super dealloc];
}
@end

static void
shared_name_keep(struct shared_name *entry, id object) {
  WMTSharedNameKeeper *keeper = [[WMTSharedNameKeeper alloc] init];
  keeper->entry = entry;
  objc_setAssociatedObject(object, keeper, keeper, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  [keeper release];
}

static void
shared_name_answer(struct shared_name *entry) {
  union {
    mach_msg_header_t header;
    char buffer[sizeof(mach_msg_header_t) + MAX_TRAILER_SIZE];
  } request;
  for (;;) {
    kern_return_t kr = mach_msg(
        &request.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(request), entry->receive, 0, MACH_PORT_NULL
    );
    if (kr == MACH_RCV_TOO_LARGE)
      continue;
    if (kr != KERN_SUCCESS)
      return;
    if (request.header.msgh_id != shared_name_request || request.header.msgh_size != sizeof(mach_msg_header_t) ||
        (request.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
        MACH_MSGH_BITS_REMOTE(request.header.msgh_bits) != MACH_MSG_TYPE_PORT_SEND_ONCE) {
      mach_msg_destroy(&request.header);
      continue;
    }
    struct shared_name_reply reply = {};
    reply.header.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    reply.header.msgh_size = sizeof(reply);
    reply.header.msgh_remote_port = request.header.msgh_remote_port;
    reply.header.msgh_id = shared_name_reply_id;
    reply.body.msgh_descriptor_count = 1;
    reply.port.name = entry->port;
    reply.port.disposition = MACH_MSG_TYPE_COPY_SEND;
    reply.port.type = MACH_MSG_PORT_DESCRIPTOR;
    /* an opener that stopped waiting left a dead name, which the failed send did not consume */
    if (mach_msg(&reply.header, MACH_SEND_MSG, sizeof(reply), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) ==
        MACH_SEND_INVALID_DEST)
      mach_port_deallocate(mach_task_self(), request.header.msgh_remote_port);
  }
}

static dispatch_queue_t
shared_name_queue(void) {
  static dispatch_once_t once;
  static dispatch_queue_t queue;
  dispatch_once(&once, ^{ queue = dispatch_queue_create("mullion-shared-names", DISPATCH_QUEUE_SERIAL); });
  return queue;
}

/* registers the name of `object`, whose port is `mach_port`; the name lasts while object does */
bool
unix_WMTBootstrapRegister(const char *name, obj_handle_t object, mach_port_t mach_port) {
  mach_port_t bp;

  if (!object || task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS)
    return false;
  struct shared_name *entry = calloc(1, sizeof(*entry));
  if (!entry || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &entry->receive) != KERN_SUCCESS) {
    free(entry);
    mach_port_deallocate(mach_task_self(), bp);
    return false;
  }
  strncpy(entry->name, name, sizeof(entry->name) - 1);
  entry->name[sizeof(entry->name) - 1] = 0;
  /* the name hands out a send right of its own to the object's port, which must be one */
  entry->port = mach_port;
  kern_return_t kr = entry->port ? mach_port_mod_refs(mach_task_self(), entry->port, MACH_PORT_RIGHT_SEND, 1)
                                 : KERN_INVALID_NAME;
  /* launchd copies the send right it is given */
  if (kr == KERN_SUCCESS) {
    kr = mach_port_insert_right(mach_task_self(), entry->receive, entry->receive, MACH_MSG_TYPE_MAKE_SEND);
    if (kr == KERN_SUCCESS) {
      kr = bootstrap_register2(bp, entry->name, entry->receive, 0);
      mach_port_deallocate(mach_task_self(), entry->receive);
    }
    if (kr != KERN_SUCCESS)
      mach_port_deallocate(mach_task_self(), entry->port);
  }
  mach_port_deallocate(mach_task_self(), bp);
  if (kr != KERN_SUCCESS) {
    mach_port_mod_refs(mach_task_self(), entry->receive, MACH_PORT_RIGHT_RECEIVE, -1);
    free(entry);
    return false;
  }
  entry->objects = 1;
  entry->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, entry->receive, 0, shared_name_queue());
  dispatch_source_set_event_handler(entry->source, ^{ shared_name_answer(entry); });
  dispatch_source_set_cancel_handler(entry->source, ^{
    mach_port_mod_refs(mach_task_self(), entry->receive, MACH_PORT_RIGHT_RECEIVE, -1);
    mach_port_deallocate(mach_task_self(), entry->port);
    free(entry);
  });
  pthread_mutex_lock(&shared_names_lock);
  entry->next = shared_names;
  shared_names = entry;
  pthread_mutex_unlock(&shared_names_lock);
  shared_name_keep(entry, (id)object);
  dispatch_resume(entry->source);
  return true;
}

/* a send right to the port of the object registered under the name: this process's own, or the answer of the
 * process that registered it. a name of this process's own is held until WMTBootstrapKeep passes the hold to the
 * object made from the port, or drops it, so the name cannot go in between */
bool
unix_WMTBootstrapLookUp(const char *name, mach_port_t *mach_port) {
  mach_port_t bp, name_port = 0, reply_port;
  char key[128];
  strncpy(key, name, sizeof(key) - 1);
  key[sizeof(key) - 1] = 0;

  *mach_port = 0;
  pthread_mutex_lock(&shared_names_lock);
  struct shared_name *entry = shared_name_find(key);
  if (entry && mach_port_mod_refs(mach_task_self(), entry->port, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS) {
    entry->objects++;
    *mach_port = entry->port;
  }
  pthread_mutex_unlock(&shared_names_lock);
  if (entry)
    return *mach_port != 0;

  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS)
    return false;
  kern_return_t kr = bootstrap_look_up(bp, key, &name_port);
  mach_port_deallocate(mach_task_self(), bp);
  if (kr != KERN_SUCCESS)
    return false;
  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply_port) != KERN_SUCCESS) {
    mach_port_deallocate(mach_task_self(), name_port);
    return false;
  }
  union {
    mach_msg_header_t request;
    struct shared_name_reply reply;
    char buffer[sizeof(struct shared_name_reply) + MAX_TRAILER_SIZE];
  } msg = {};
  msg.request.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
  msg.request.msgh_size = sizeof(msg.request);
  msg.request.msgh_remote_port = name_port;
  msg.request.msgh_local_port = reply_port;
  msg.request.msgh_id = shared_name_request;
  /* a registering process that has gone answers with a send-once notification, not a port */
  kr = mach_msg(
      &msg.request, MACH_SEND_MSG | MACH_RCV_MSG | MACH_SEND_TIMEOUT | MACH_RCV_TIMEOUT, sizeof(msg.request),
      sizeof(msg), reply_port, 5000, MACH_PORT_NULL
  );
  /* a request that was not sent comes back with its rights */
  if (kr == MACH_SEND_TIMED_OUT || kr == MACH_SEND_INTERRUPTED)
    mach_msg_destroy(&msg.request);
  if (kr == KERN_SUCCESS) {
    if (msg.reply.header.msgh_id == shared_name_reply_id && (msg.reply.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
        msg.reply.body.msgh_descriptor_count == 1 && msg.reply.port.type == MACH_MSG_PORT_DESCRIPTOR &&
        msg.reply.port.disposition == MACH_MSG_TYPE_PORT_SEND)
      *mach_port = msg.reply.port.name;
    else
      mach_msg_destroy(&msg.reply.header);
  }
  mach_port_mod_refs(mach_task_self(), reply_port, MACH_PORT_RIGHT_RECEIVE, -1);
  mach_port_deallocate(mach_task_self(), name_port);
  return *mach_port != 0;
}

/* passes the hold WMTBootstrapLookUp took on a name of this process to `object`, made from the port, which then
 * keeps the name as its registrant does; without an object the hold is dropped. a name another process registered
 * is kept by that process's objects alone */
void
unix_WMTBootstrapKeep(const char *name, obj_handle_t object) {
  char key[128];
  strncpy(key, name, sizeof(key) - 1);
  key[sizeof(key) - 1] = 0;
  pthread_mutex_lock(&shared_names_lock);
  struct shared_name *entry = shared_name_find(key);
  pthread_mutex_unlock(&shared_names_lock);
  if (entry && object)
    shared_name_keep(entry, (id)object);
  else if (entry)
    shared_name_release(entry);
}


@interface MTLSharedEventHandle ()

- (mach_port_t)eventPort;

@end

mach_port_t
unix_MTLSharedEvent_createMachPort(obj_handle_t event_handle) {
  @autoreleasepool {
    id<MTLSharedEvent> event = (id<MTLSharedEvent>)event_handle;
    MTLSharedEventHandle *handle = [event newSharedEventHandle];
    mach_port_t port = [handle eventPort];

    // The eventPort method returns a send right that's owned by the handle.
    // We need to add our own send right since we're keeping the port but releasing the handle.
    // This increments the send right count so the port remains valid.
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1);

    [handle release];
    return port;
  }
}

obj_handle_t
unix_MTLDevice_newSharedEventWithMachPort(obj_handle_t device, mach_port_t mach_port) {
  @autoreleasepool {
    id<MTLDeviceSharedEventSPI> deviceSPI = (id<MTLDeviceSharedEventSPI>)device;
    return (obj_handle_t)[deviceSPI newSharedEventWithMachPort:mach_port];
  }
}
