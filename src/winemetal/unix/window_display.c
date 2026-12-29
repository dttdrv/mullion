#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <simd/simd.h>
#import <Cocoa/Cocoa.h>
#import <ColorSync/ColorSync.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include "objc/objc-runtime.h"
#include "bridge_internal.h"
#include "display_cache.h"
#include "mullion_occlusion.h"
#include "mullion_placement.h"


void
execute_on_main(dispatch_block_t block) {
  if ([NSThread isMainThread]) {
    block();
  } else {
    dispatch_sync(dispatch_get_main_queue(), block);
  }
}



obj_handle_t unix_MTLCaptureManager_sharedCaptureManager(void) { return (obj_handle_t)[MTLCaptureManager sharedCaptureManager]; }
void unix_MTLCaptureManager_stopCapture(obj_handle_t mgr) { [(MTLCaptureManager *)mgr stopCapture]; }
void unix_DeveloperHUDProperties_remove(obj_handle_t obj, obj_handle_t label) { ((void (*)(id, SEL, id))objc_msgSend)((id)obj, @selector(remove:), (id)label); }
obj_handle_t unix_MetalDrawable_texture(obj_handle_t drawable) { return (obj_handle_t)[(id<CAMetalDrawable>)drawable texture]; }
obj_handle_t unix_MetalLayer_nextDrawable(obj_handle_t layer) { return (obj_handle_t)[(CAMetalLayer *)layer nextDrawable]; }
uint32_t unix_WMTGetPrimaryDisplayId(void) { return CGMainDisplayID(); }


bool
unix_MTLCaptureManager_startCapture(obj_handle_t mgr, struct WMTCaptureInfo *info) {
  MTLCaptureDescriptor *desc = [[MTLCaptureDescriptor alloc] init];
  desc.destination = (MTLCaptureDestination)info->destination;
  desc.captureObject = (id)info->capture_object;
  NSString *path_str = [[NSString alloc] initWithCString:info->output_url.ptr encoding:NSUTF8StringEncoding];
  NSURL *url = [[NSURL alloc] initFileURLWithPath:path_str];
  desc.outputURL = url;
  NSError *error = nil;
  MTLCaptureManager *manager = (MTLCaptureManager *)mgr;
  // a capture that does not start says why in <trace>.error.txt (and on stderr): Metal starts none without
  // MTL_CAPTURE_ENABLED=1 in the process's environment, or where the trace already exists
  bool started = [manager startCaptureWithDescriptor:desc error:&error];
  if (!started) {
    NSString *why = [NSString stringWithFormat:@"Metal did not start the capture (trace documents supported: %d): %@\n",
                                               (int)[manager supportsDestination:desc.destination],
                                               error ? error.localizedDescription : @"no error given"];
    fprintf(stderr, "mullion: %s", why.UTF8String);
    [why writeToFile:[path_str stringByAppendingString:@".error.txt"] atomically:YES encoding:NSUTF8StringEncoding
               error:nil];
  }
  [url release];
  [path_str release];
  [desc release];
  return started;
}


static bool
developer_hud_uses_metric_service(void) {
  NSOperatingSystemVersion version = [NSProcessInfo processInfo].operatingSystemVersion;
  return version.majorVersion >= 27;
}

obj_handle_t
unix_DeveloperHUDProperties_instance(void) {
  Class cls = objc_lookUpClass(
      developer_hud_uses_metric_service()
          ? "MTLHUDService"
          : "_CADeveloperHUDProperties"
  );
  return (obj_handle_t)((id(*)(id, SEL))objc_msgSend)((id)cls, @selector(instance));
}

bool
unix_DeveloperHUDProperties_addLabel(obj_handle_t obj, obj_handle_t label, obj_handle_t after) {
  if (developer_hud_uses_metric_service()) {
    return ((bool (*)(id, SEL, id, id, id, id, uint32_t, uint32_t, uint32_t, uint64_t))objc_msgSend)(
        (id)obj,
        @selector(insertMetric:after:name:unit:nameColor:valueColor:visualType:options:),
        (id)label,
        (id)after,
        @"",
        @"",
        UINT32_MAX,
        UINT32_MAX,
        1u,
        0u
    );
  } else {
    return ((bool (*)(id, SEL, id, id))objc_msgSend)(
        (id)obj,
        @selector(addLabel:after:),
        (id)label,
        (id)after
    );
  }
}

void
unix_DeveloperHUDProperties_updateLabel(obj_handle_t obj, obj_handle_t label, obj_handle_t value) {
  ((void (*)(id, SEL, id, id))objc_msgSend)((id)obj, @selector(updateLabel:value:), (id)label, (id)value);
}


void
unix_MetalLayer_setProps(obj_handle_t layer_handle, const struct WMTLayerProps *props) {
  CAMetalLayer *layer = (CAMetalLayer *)layer_handle;
  // a present sets them all each frame, and each setting waits for the main thread: only a change is set
  if (layer.device == (id<MTLDevice>)props->device && layer.opaque == props->opaque &&
      layer.framebufferOnly == props->framebuffer_only && layer.contentsScale == props->contents_scale &&
      layer.displaySyncEnabled == props->display_sync_enabled &&
      CGSizeEqualToSize(layer.drawableSize, CGSizeMake(props->drawable_width, props->drawable_height)) &&
      layer.pixelFormat == to_metal_pixel_format(props->pixel_format))
    return;
  execute_on_main(^{
    layer.device = (id<MTLDevice>)props->device;
    layer.opaque = props->opaque;
    layer.framebufferOnly = props->framebuffer_only;
    layer.contentsScale = props->contents_scale;
    layer.displaySyncEnabled = props->display_sync_enabled;
    layer.drawableSize = CGSizeMake(props->drawable_width, props->drawable_height);
    layer.pixelFormat = to_metal_pixel_format(props->pixel_format);
  });
}

void
unix_MetalLayer_getProps(obj_handle_t layer_handle, struct WMTLayerProps *props) {
  CAMetalLayer *layer = (CAMetalLayer *)layer_handle;
  props->device = (obj_handle_t)layer.device;
  props->opaque = layer.opaque;
  props->framebuffer_only = layer.framebufferOnly;
  props->contents_scale = layer.contentsScale;
  props->display_sync_enabled = layer.displaySyncEnabled;
  props->drawable_height = layer.drawableSize.height;
  props->drawable_width = layer.drawableSize.width;
  props->pixel_format = layer.pixelFormat;
  props->bounds_width = layer.bounds.size.width;
  props->bounds_height = layer.bounds.size.height;
}

typedef struct macdrv_opaque_metal_device *macdrv_metal_device;
typedef struct macdrv_opaque_metal_view *macdrv_metal_view;
typedef struct macdrv_opaque_metal_layer *macdrv_metal_layer;
typedef struct macdrv_opaque_view *macdrv_view;
typedef struct macdrv_opaque_window *macdrv_window;
typedef struct macdrv_opaque_window_data *macdrv_window_data;
typedef struct opaque_window_surface *window_surface;
typedef struct opaque_HWND *HWND;
struct macdrv_win_data {
  HWND hwnd; /* hwnd that this private data belongs to */
  macdrv_window cocoa_window;
  macdrv_view cocoa_view;
  macdrv_view client_cocoa_view;
};

struct macdrv_functions_t {
  void (*macdrv_init_display_devices)(BOOL);
  struct macdrv_win_data *(*get_win_data)(HWND hwnd);
  void (*release_win_data)(struct macdrv_win_data *data);
  macdrv_window (*macdrv_get_cocoa_window)(HWND hwnd, BOOL require_on_screen);
  macdrv_metal_device (*macdrv_create_metal_device)(void);
  void (*macdrv_release_metal_device)(macdrv_metal_device d);
  macdrv_metal_view (*macdrv_view_create_metal_view)(macdrv_view v, macdrv_metal_device d);
  macdrv_metal_layer (*macdrv_view_get_metal_layer)(macdrv_metal_view v);
  void (*macdrv_view_release_metal_view)(macdrv_metal_view v);
  void (*on_main_thread)(dispatch_block_t b);
};

// a Metal layer over a window's client area, and the view that shows it once the main thread has made it. mouse
// events go to Wine's views under it
@interface MullionMetalView : NSView
@end

@implementation MullionMetalView
- (NSView *)hitTest:(NSPoint)point {
  return nil;
}
@end

@interface MullionMetalHost : NSObject {
@public
  CAMetalLayer *layer;
  NSView *view;
  macdrv_metal_view macdrv_metal;
  NSWindow *observed_window;
  _Atomic(CGDirectDisplayID) display_id;
  struct WMTOcclusionState occlusion;
  struct WMTWindowPlacement last_placement;
  bool has_placement;
}
@end

static void MullionUpdateOcclusion(MullionMetalHost *host, NSWindow *window);

@implementation MullionMetalHost
- (instancetype)init {
  if ((self = [super init])) {
    atomic_init(&display_id, 0);
    WMTOcclusionStateInit(&occlusion);
  }
  return self;
}

- (void)occlusionChanged:(NSNotification *)note {
  MullionUpdateOcclusion(self, note.object);
}

- (void)screenChanged:(NSNotification *)note {
  NSScreen *screen = observed_window.screen;
  atomic_store_explicit(&display_id, [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue], memory_order_relaxed);
}

- (void)observeWindow:(NSWindow *)window {
  if (observed_window == window)
    return;
  NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
  if (observed_window)
    [center removeObserver:self];
  observed_window = window;
  if (window) {
    [center addObserver:self selector:@selector(screenChanged:) name:NSWindowDidChangeScreenNotification object:window];
    [center addObserver:self selector:@selector(windowClosing:) name:NSWindowWillCloseNotification object:window];
    [center addObserver:self selector:@selector(occlusionChanged:)
                   name:NSWindowDidChangeOcclusionStateNotification object:window];
  }
  [self screenChanged:nil];
  // visible until macOS reports a change: a window not on screen yet reads as occluded, though it is shown at once
  WMTOcclusionStateSet(&occlusion, false);
}

- (void)windowClosing:(NSNotification *)note {
  [self observeWindow:nil];
}

// winemac.drv can move its view to a different window without moving either window between screens
- (void)followDriverView {
  NSView *nsview = (NSView *)macdrv_metal;
  dispatch_async(dispatch_get_main_queue(), ^{
    if (!WMTOcclusionStateIsReleased(&self->occlusion))
      [self observeWindow:nsview.window];
  });
}

- (void)dealloc {
  WMTOcclusionStateDestroy(&occlusion);
  [super dealloc];
}
@end

static void
MullionApplyPlacement(MullionMetalHost *host, NSWindow *window, struct WMTWindowPlacement placement) {
  NSScreen *primary = NSScreen.screens.firstObject;
  if (!primary || primary.frame.size.width <= 0 || primary.frame.size.height <= 0)
    return;
  NSView *content = window.contentView;
  if (!content || content.bounds.size.width <= 0 || content.bounds.size.height <= 0)
    return;
  struct WMTPlacementRect rect = WMTComputeWindowPlacementRect(
      placement, primary.frame.size.width, primary.frame.size.height, content.bounds.size.width,
      content.bounds.size.height, content.isFlipped
  );
  NSRect area = NSMakeRect(rect.x, rect.y, rect.width, rect.height);
  if (!host->view) {
    host->view = [[MullionMetalView alloc] initWithFrame:area];
    host->view.layer = host->layer;
    host->view.wantsLayer = YES;
  }
  // a window given another parent takes its view along
  if (host->view.superview != content)
    [content addSubview:host->view positioned:NSWindowAbove relativeTo:nil];
  if (!NSEqualRects(host->view.frame, area))
    host->view.frame = area;
  host->last_placement = placement;
  host->has_placement = true;
}

static void
MullionUpdateOcclusion(MullionMetalHost *host, NSWindow *window) {
  if (WMTOcclusionStateIsReleased(&host->occlusion))
    return;
  bool is_occluded = window && !(window.occlusionState & NSWindowOcclusionStateVisible);
  WMTOcclusionStateSet(&host->occlusion, is_occluded);
  if (!is_occluded && !host->macdrv_metal && window && host->has_placement)
    MullionApplyPlacement(host, window, host->last_placement);
}

// puts a host's view over its window's client area, making it when it is not there yet. on the main thread
static void
MullionPlace(MullionMetalHost *host, struct WMTWindowPlacement placement) {
  if (WMTOcclusionStateIsReleased(&host->occlusion))
    return;
  for (NSWindow *window in [NSApp windows]) {
    // a 32-bit program's handle is the low half of Wine's
    if (![window respondsToSelector:@selector(hwnd)] ||
        (uint32_t)(uintptr_t)((void *(*)(id, SEL))objc_msgSend)(window, @selector(hwnd)) != (uint32_t)placement.top_level)
      continue;
    MullionApplyPlacement(host, window, placement);
    [host observeWindow:window];
    return;
  }
  NSLog(@"winemetal: no window to present %#llx in", placement.top_level);
}

obj_handle_t
unix_CreateMetalViewFromHWND(
    intptr_t hwnd, const struct WMTWindowPlacement *placement_in, obj_handle_t device, obj_handle_t *layer
) {
  *layer = NULL_OBJECT_HANDLE;

  struct macdrv_win_data *(*pfn_get_win_data)(HWND hwnd) = NULL;
  void (*pfn_release_win_data)(struct macdrv_win_data *data) = NULL;
  macdrv_metal_view (*pfn_macdrv_view_create_metal_view)(macdrv_view v, macdrv_metal_device d) = NULL;
  macdrv_metal_layer (*pfn_macdrv_view_get_metal_layer)(macdrv_metal_view v) = NULL;

  struct macdrv_functions_t *macdrv_functions;
  if ((macdrv_functions = dlsym(RTLD_DEFAULT, "macdrv_functions"))) {
    pfn_get_win_data = macdrv_functions->get_win_data;
    pfn_release_win_data = macdrv_functions->release_win_data;
    pfn_macdrv_view_create_metal_view = macdrv_functions->macdrv_view_create_metal_view;
    pfn_macdrv_view_get_metal_layer = macdrv_functions->macdrv_view_get_metal_layer;
  } else {
    pfn_get_win_data = dlsym(RTLD_DEFAULT, "get_win_data");
    pfn_release_win_data = dlsym(RTLD_DEFAULT, "release_win_data");
    pfn_macdrv_view_create_metal_view = dlsym(RTLD_DEFAULT, "macdrv_view_create_metal_view");
    pfn_macdrv_view_get_metal_layer = dlsym(RTLD_DEFAULT, "macdrv_view_get_metal_layer");
  }

  obj_handle_t ret = NULL_OBJECT_HANDLE;
  if (pfn_get_win_data && pfn_release_win_data && pfn_macdrv_view_create_metal_view &&
      pfn_macdrv_view_get_metal_layer) {
    struct macdrv_win_data *win_data = pfn_get_win_data((HWND)hwnd);
    macdrv_metal_view view =
        pfn_macdrv_view_create_metal_view(win_data->client_cocoa_view, (macdrv_metal_device)device);
    if (view) {
      MullionMetalHost *host = [[MullionMetalHost alloc] init];
      host->macdrv_metal = view;
      ret = (obj_handle_t)host;
      *layer = (obj_handle_t)pfn_macdrv_view_get_metal_layer(view);
      [host followDriverView];
    }
    pfn_release_win_data(win_data);
  } else if (objc_getClass("WineWindow")) {
    // a Wine whose winemac.drv exports nothing (WineHQ's) still has its Cocoa window in the process. the layer is
    // made here and shown later, by the main thread, which this one must not wait for: it may be waiting on us
    MullionMetalHost *host = [[MullionMetalHost alloc] init];
    // a layer made outside a committed transaction never shows, and this thread has no run loop to commit one
    [CATransaction begin];
    host->layer = [[CAMetalLayer alloc] init];
    host->layer.device = (id<MTLDevice>)device;
    [CATransaction commit];
    [CATransaction flush];
    ret = (obj_handle_t)host;
    *layer = (obj_handle_t)host->layer;
    struct WMTWindowPlacement placement = *placement_in;
    dispatch_async(dispatch_get_main_queue(), ^{
      MullionPlace(host, placement);
    });
  }

  return ret;
}

// a host's view does not follow its window: whoever presents says where the window is now. winemac.drv's own views
// follow theirs
bool
unix_MetalView_setPlacement(obj_handle_t view, const struct WMTWindowPlacement *placement_in) {
  MullionMetalHost *host = (MullionMetalHost *)view;
  // winemac.drv places its own views
  if (!([host isKindOfClass:[MullionMetalHost class]] && !host->macdrv_metal))
    return false;
  struct WMTWindowPlacement placement = *placement_in;
  // the release of the host waits in the same queue, behind this
  dispatch_async(dispatch_get_main_queue(), ^{
    MullionPlace(host, placement);
  });
  return true;
}

bool
unix_MetalView_isOccluded(obj_handle_t view) {
  if (view && [(id)view isKindOfClass:[MullionMetalHost class]]) {
    MullionMetalHost *host = (MullionMetalHost *)view;
    return WMTOcclusionStateIsOccluded(&host->occlusion);
  }
  return false;
}

bool
unix_MetalView_waitUntilVisible(obj_handle_t view, uint32_t timeout_ms) {
  if (!view || ![(id)view isKindOfClass:[MullionMetalHost class]])
    return true;
  MullionMetalHost *host = [(MullionMetalHost *)view retain];
  bool visible = WMTOcclusionStateWaitUntilVisible(&host->occlusion, timeout_ms);
  [host release];
  return visible;
}

void
unix_ReleaseMetalView(obj_handle_t view) {
  void (*pfn_macdrv_view_release_metal_view)(macdrv_metal_view v) = NULL;

  struct macdrv_functions_t *macdrv_functions;
  if ((macdrv_functions = dlsym(RTLD_DEFAULT, "macdrv_functions"))) {
    pfn_macdrv_view_release_metal_view = macdrv_functions->macdrv_view_release_metal_view;
  } else {
    pfn_macdrv_view_release_metal_view = dlsym(RTLD_DEFAULT, "macdrv_view_release_metal_view");
  }

  if ([(id)view isKindOfClass:[MullionMetalHost class]]) {
    MullionMetalHost *host = (MullionMetalHost *)view;
    macdrv_metal_view mv = host->macdrv_metal;
    WMTOcclusionStateRelease(&host->occlusion);
    if (mv && pfn_macdrv_view_release_metal_view)
      pfn_macdrv_view_release_metal_view(mv);
    dispatch_async(dispatch_get_main_queue(), ^{
      [host observeWindow:nil];
      host->macdrv_metal = NULL;
      [host->view removeFromSuperview];
      [host->view release];
      [host->layer release];
      [host release];
    });
  }
}


CFStringRef
GetColorSpaceName(enum WMTColorSpace colorspace) {
  switch (colorspace) {
  case WMTColorSpaceSRGB:
    return kCGColorSpaceSRGB;
  case WMTColorSpaceSRGBLinear:
  case WMTColorSpaceHDR_scRGB:
    return kCGColorSpaceExtendedLinearSRGB;
  case WMTColorSpaceBT2020:
    return kCGColorSpaceITUR_2020_sRGBGamma;
  case WMTColorSpaceHDR_PQ:
    return kCGColorSpaceITUR_2100_PQ;
  default:
    return nil;
  }
}

bool
unix_CGColorSpace_checkColorSpaceSupported(enum WMTColorSpace colorspace) {
  static uint8_t supported_mask = 0;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    static const enum WMTColorSpace kAllColorSpaces[] = {
        WMTColorSpaceSRGB,
        WMTColorSpaceSRGBLinear,
        WMTColorSpaceBT2020,
        WMTColorSpaceHDR_PQ,
        WMTColorSpaceHDR_scRGB,
    };
    uint8_t mask = 0;
    for (size_t i = 0; i < sizeof(kAllColorSpaces) / sizeof(kAllColorSpaces[0]); i++) {
      CFStringRef name = GetColorSpaceName(kAllColorSpaces[i]);
      if (!name)
        continue;
      CGColorSpaceRef ref = CGColorSpaceCreateWithName(name);
      if (ref) {
        CGColorSpaceRelease(ref);
        mask |= (uint8_t)(1u << (uint64_t)kAllColorSpaces[i]);
      }
    }
    supported_mask = mask;
  });
  uint64_t cs = colorspace;
  return (cs < 8u) && ((supported_mask & (uint8_t)(1u << cs)) != 0);
}

bool
unix_MetalLayer_setColorSpace(obj_handle_t layer_handle, enum WMTColorSpace colorspace) {
  CAMetalLayer *layer = (CAMetalLayer *)layer_handle;
  CFStringRef name = GetColorSpaceName(colorspace);
  if (!name)
    return false;
  CFStringRef current = layer.colorspace ? CGColorSpaceGetName(layer.colorspace) : NULL;
  if (current && CFEqual(current, name) && layer.wantsExtendedDynamicRangeContent == WMT_COLORSPACE_IS_HDR(colorspace))
    return true;
  CGColorSpaceRef ref = CGColorSpaceCreateWithName(name);
  if (!ref)
    return false;
  execute_on_main(^{
    layer.colorspace = ref;
    layer.wantsExtendedDynamicRangeContent = WMT_COLORSPACE_IS_HDR(colorspace);
    CGColorSpaceRelease(ref);
  });
  return true;
}

static struct WMTDisplayCache g_display_cache;
static dispatch_once_t g_display_cache_once;

static void
DisplayReconfigCallback(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *user_info) {
  (void)display;
  (void)user_info;
  if (!(flags & kCGDisplayBeginConfigurationFlag))
    WMTDisplayCacheInvalidate(&g_display_cache);
}

static void
DisplayProfileChangeCallback(
    CFNotificationCenterRef center, void *observer, CFNotificationName name, const void *object, CFDictionaryRef info
) {
  (void)center; (void)observer; (void)name; (void)object; (void)info;
  WMTDisplayCacheInvalidate(&g_display_cache);
}

static void
EnsureDisplayCacheInitialized(void) {
  dispatch_once(&g_display_cache_once, ^{
    WMTDisplayCacheInit(&g_display_cache);
    CGDisplayRegisterReconfigurationCallback(DisplayReconfigCallback, NULL);
    if (kColorSyncDisplayDeviceProfilesNotification) {
      CFNotificationCenterAddObserver(
          CFNotificationCenterGetDistributedCenter(), &g_display_cache, DisplayProfileChangeCallback,
          kColorSyncDisplayDeviceProfilesNotification, NULL, CFNotificationSuspensionBehaviorDeliverImmediately
      );
    }
  });
}

uint32_t
unix_WMTGetSecondaryDisplayId(void) {
  EnsureDisplayCacheInitialized();

  uint32_t cached_id = kCGNullDirectDisplay;
  uint64_t observed_gen = 0;
  if (WMTDisplayCacheLookupSecondary(&g_display_cache, &cached_id, &observed_gen))
    return cached_id;

  CGDirectDisplayID result = kCGNullDirectDisplay;
  uint32_t count = 0;
  CGGetOnlineDisplayList(0, NULL, &count);

  if (count > 0) {
    CGDirectDisplayID main_display = CGMainDisplayID();
    CGDirectDisplayID displays[count];
    CGGetOnlineDisplayList(count, displays, &count);

    for (uint32_t i = 0; i < count; i++) {
      CGDirectDisplayID id = displays[i];
      if (id == main_display)
        continue;
      if (CGDisplayMirrorsDisplay(id) != kCGNullDirectDisplay)
        continue;
      result = id;
      break;
    }
  }

  WMTDisplayCacheStoreSecondary(&g_display_cache, observed_gen, result);
  return result;
}

// Wine numbers the online displays that mirror no other in their order, with the main one and the first exchanged
uint32_t
unix_WMTGetDisplayId(uint32_t number) {
  CGDirectDisplayID displays[WMT_DISPLAY_CACHE_CAPACITY];
  uint32_t online = 0, count = 0, main_index = 0;
  CGGetOnlineDisplayList(WMT_DISPLAY_CACHE_CAPACITY, displays, &online);
  for (uint32_t i = 0; i < online; i++) {
    if (CGDisplayMirrorsDisplay(displays[i]) != kCGNullDirectDisplay)
      continue;
    if (CGDisplayIsMain(displays[i]))
      main_index = count;
    displays[count++] = displays[i];
  }
  const uint64_t index = (uint64_t)number - 1;
  return index >= count ? kCGNullDirectDisplay
                        : displays[index == 0 ? main_index : index == main_index ? 0 : index];
}

// the s15Fixed16 numbers of an ICC tag of the type `sig` ('XYZ ' or 'sf32')
static bool
GetProfileNumbers(ColorSyncProfileRef profile, CFStringRef tag, uint32_t sig, double *out, size_t count) {
  CFDataRef data = ColorSyncProfileCopyTag(profile, tag);
  if (!data)
    return false;
  // the type, 4 reserved bytes, the numbers
  uint32_t words[2 + 9];
  size_t size = (2 + count) * sizeof(uint32_t);
  bool found = CFDataGetLength(data) >= (CFIndex)size;
  if (found) {
    memcpy(words, CFDataGetBytePtr(data), size);
    found = __builtin_bswap32(words[0]) == sig;
    for (size_t i = 0; i < count; i++)
      out[i] = (int32_t)__builtin_bswap32(words[2 + i]) / 65536.0;
  }
  CFRelease(data);
  return found;
}

// the display's own chromaticities. a profile holds its colorants adapted to D50: by its 'chad' matrix, or without one
// from the white of its 'wtpt' tag, by the Bradford matrix (ICC.1, Annex E)
static bool
GetDisplayColorGamut(ColorSyncProfileRef profile, struct WMTDisplayCachedProperties *props_out) {
  static const simd_double3 d50 = {0.9642, 1.0, 0.8249};
  simd_double3 colors[4];
  const CFStringRef tags[] = {
      kColorSyncSigMediaWhitePointTag, kColorSyncSigRedColorantTag, kColorSyncSigGreenColorantTag,
      kColorSyncSigBlueColorantTag
  };
  float *const outs[] = {
      props_out->white_points, props_out->red_primaries, props_out->green_primaries, props_out->blue_primaries
  };
  double numbers[9];
  for (int i = 0; i < 4; i++) {
    if (!GetProfileNumbers(profile, tags[i], 'XYZ ', numbers, 3))
      return false;
    colors[i] = simd_make_double3(numbers[0], numbers[1], numbers[2]);
  }
  simd_double3x3 from_d50;
  if (GetProfileNumbers(profile, CFSTR("chad"), 'sf32', numbers, 9)) {
    from_d50 = simd_inverse(simd_matrix_from_rows(
        simd_make_double3(numbers[0], numbers[1], numbers[2]), simd_make_double3(numbers[3], numbers[4], numbers[5]),
        simd_make_double3(numbers[6], numbers[7], numbers[8])
    ));
  } else {
    const simd_double3x3 bradford = simd_matrix_from_rows(
        simd_make_double3(0.8951, 0.2664, -0.1614), simd_make_double3(-0.7502, 1.7135, 0.0367),
        simd_make_double3(0.0389, -0.0685, 1.0296)
    );
    simd_double3 scale = simd_mul(bradford, colors[0]) / simd_mul(bradford, d50);
    from_d50 = simd_mul(simd_inverse(bradford), simd_mul(simd_diagonal_matrix(scale), bradford));
  }
  colors[0] = d50;
  for (int i = 0; i < 4; i++) {
    simd_double3 native = simd_mul(from_d50, colors[i]);
    outs[i][0] = native.x / simd_reduce_add(native);
    outs[i][1] = native.y / simd_reduce_add(native);
  }
  return true;
}

NSScreen *
GetNSScreenForDisplayID(CGDirectDisplayID display_id) {
  for (NSScreen *screen in [NSScreen screens]) {
    CGDirectDisplayID id = [[[screen deviceDescription] objectForKey:@"NSScreenNumber"] unsignedIntValue];
    if (id == display_id) {
      return screen;
    }
  }
  return nil;
}

// a display's mode and color properties, from the cache, or read and cached where it has none for the display's
// current configuration
static struct WMTDisplayCachedProperties
GetDisplayProperties(CGDirectDisplayID display_id) {
  EnsureDisplayCacheInitialized();
  struct WMTDisplayCachedProperties props = {0};
  uint64_t observed_gen = 0;
  if (!WMTDisplayCacheLookup(&g_display_cache, display_id, &props, &observed_gen)) {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display_id);
    props.refresh_rate = mode ? CGDisplayModeGetRefreshRate(mode) : 0;
    CGDisplayModeRelease(mode);
    ColorSyncProfileRef profile = ColorSyncProfileCreateWithDisplayID(display_id);
    if (!profile || !GetDisplayColorGamut(profile, &props)) {
      ColorSyncProfileRef fallback = ColorSyncProfileCreateWithName(kColorSyncGenericRGBProfile);
      if (fallback) {
        GetDisplayColorGamut(fallback, &props);
        CFRelease(fallback);
      }
    }
    if (profile)
      CFRelease(profile);
    WMTDisplayCacheStore(&g_display_cache, display_id, observed_gen, &props);
  }
  return props;
}

void
unix_WMTGetDisplayDescription(uint32_t display_id, struct WMTDisplayDescription *desc_out) {
  struct WMTDisplayCachedProperties props = GetDisplayProperties(display_id);

  memcpy(desc_out->red_primaries, props.red_primaries, sizeof(props.red_primaries));
  memcpy(desc_out->green_primaries, props.green_primaries, sizeof(props.green_primaries));
  memcpy(desc_out->blue_primaries, props.blue_primaries, sizeof(props.blue_primaries));
  memcpy(desc_out->white_points, props.white_points, sizeof(props.white_points));
  desc_out->refresh_rate = props.refresh_rate;

  @autoreleasepool {
    NSScreen *screen = GetNSScreenForDisplayID(display_id);
    if (screen) {
      desc_out->maximum_edr_color_component_value = [screen maximumExtendedDynamicRangeColorComponentValue];
      desc_out->maximum_reference_edr_color_component_value =
          [screen maximumReferenceExtendedDynamicRangeColorComponentValue];
      desc_out->maximum_potential_edr_color_component_value =
          [screen maximumPotentialExtendedDynamicRangeColorComponentValue];
    } else {
      desc_out->maximum_edr_color_component_value = 1.0;
      desc_out->maximum_reference_edr_color_component_value = 0.0;
      desc_out->maximum_potential_edr_color_component_value = 1.0;
    }
  }
}

uint64_t
unix_WMTGetDisplayGeneration(void) {
  EnsureDisplayCacheInitialized();
  return WMTDisplayCacheGeneration(&g_display_cache);
}

void
unix_WMTGetScreenTiming(obj_handle_t view, struct WMTScreenTiming *timing) {
  CGDirectDisplayID display_id = timing->display_id;
  memset(timing, 0, sizeof(*timing));

  // an application thread presents, and it has no autorelease pool
  @autoreleasepool {
    if (view && [(id)view isKindOfClass:[MullionMetalHost class]]) {
      MullionMetalHost *host = (MullionMetalHost *)view;
      if (host->macdrv_metal)
        [host followDriverView];
      // the window and its view belong to the main thread
      display_id = atomic_load_explicit(&host->display_id, memory_order_relaxed);
    }
    if (!display_id)
      return;

    NSScreen *screen = GetNSScreenForDisplayID(display_id);
    if (!view && display_id != CGMainDisplayID() && (!screen || NSScreen.screens.count != 2))
      return;
    timing->display_id = display_id;
    timing->mode_refresh_rate = GetDisplayProperties(display_id).refresh_rate;
    if (screen) {
      timing->minimum_refresh_interval = screen.minimumRefreshInterval;
      timing->maximum_refresh_interval = screen.maximumRefreshInterval;
      timing->update_granularity = screen.displayUpdateGranularity;
      timing->last_update = screen.lastDisplayUpdateTimestamp;
    }
    timing->now = CACurrentMediaTime();
  }
}

struct DisplaySetting {
  uint64_t version;
  enum WMTColorSpace colorspace;
  struct WMTHDRMetadata hdr_metadata;
};

struct DisplaySetting g_display_settings[2] = {{0, 0, {}}, {0, 0, {}}};


bool
unix_WMTQueryDisplaySetting(uint32_t display_id, enum WMTColorSpace *colorspace, struct WMTHDRMetadata *value) {
  struct DisplaySetting *setting = &g_display_settings[display_id == CGMainDisplayID()];
  if (setting->version) {
    *value = setting->hdr_metadata;
    *colorspace = setting->colorspace;
    return true;
  }
  return false;
}

void
unix_WMTUpdateDisplaySetting(uint32_t display_id, enum WMTColorSpace colorspace, const struct WMTHDRMetadata *value) {
  struct DisplaySetting *setting = &g_display_settings[display_id == CGMainDisplayID()];
  if (value) {
    setting->hdr_metadata = *value;
    setting->colorspace = colorspace;
    setting->version++;
  } else {
    setting->version = 0;
  }
}

void
unix_WMTQueryDisplaySettingForLayer(
    obj_handle_t layer_handle, uint64_t *version, enum WMTColorSpace *colorspace,
    struct WMTHDRMetadata *hdr_metadata_out, struct WMTEDRValue *edr_value
) {
  CAMetalLayer *layer = (CAMetalLayer *)layer_handle;

  *version = 0;
  *colorspace = WMTColorSpaceSRGB;
  edr_value->maximum_edr_color_component_value = 1.0;
  edr_value->maximum_potential_edr_color_component_value = 1.0;

  // an application thread presents, and it has no autorelease pool
  @autoreleasepool {
    if (![layer.delegate isKindOfClass:NSView.class])
      return;

    NSView *view = (NSView *)layer.delegate;
    if (!view.window)
      return;

    if (!view.window.screen)
      return;

    NSScreen *screen = view.window.screen;
    // which screen it is matters only once a setting is stored for one, and deviceDescription costs 12 us to ask
    if (g_display_settings[0].version || g_display_settings[1].version) {
      CGDirectDisplayID id = [[[screen deviceDescription] objectForKey:@"NSScreenNumber"] unsignedIntValue];
      struct DisplaySetting *setting = &g_display_settings[id == CGMainDisplayID()];
      *hdr_metadata_out = setting->hdr_metadata;
      *version = setting->version;
      *colorspace = setting->colorspace;
    }
    edr_value->maximum_edr_color_component_value =
        layer.wantsExtendedDynamicRangeContent ? screen.maximumExtendedDynamicRangeColorComponentValue : 1.0;
    edr_value->maximum_potential_edr_color_component_value =
        screen.maximumPotentialExtendedDynamicRangeColorComponentValue;
  }
}


obj_handle_t
unix_WMTPresentStatistics_new(void) {
  struct WMTPresentStatistics statistics = {0};
  return (obj_handle_t)[[NSMutableData alloc] initWithBytes:&statistics length:sizeof(statistics)];
}

static void
count_present(NSMutableData *data, uint64_t number, double time) {
  @synchronized(data) {
    struct WMTPresentStatistics *statistics = data.mutableBytes;
    if (number > statistics->shown) {
      if (!statistics->shown)
        statistics->since = time;
      statistics->shown = number;
      statistics->shown_time = time;
    }
  }
}

void
unix_MetalDrawable_countPresent(obj_handle_t drawable_handle, obj_handle_t statistics, uint64_t number) {
  NSMutableData *data = (NSMutableData *)statistics;
  if (!drawable_handle) {
    count_present(data, number, CACurrentMediaTime());
    return;
  }
  // the copied handler keeps `data` until it runs; a drawable that was never shown has a presentedTime of 0
  [(id<MTLDrawable>)drawable_handle addPresentedHandler:^(id<MTLDrawable> drawable) {
    if (drawable.presentedTime)
      count_present(data, number, drawable.presentedTime);
  }];
}

void
unix_WMTPresentStatistics_get(obj_handle_t statistics, struct WMTPresentStatistics *out) {
  NSMutableData *data = (NSMutableData *)statistics;
  @synchronized(data) {
    *out = *(const struct WMTPresentStatistics *)data.bytes;
  }
  out->now = CACurrentMediaTime();
}
