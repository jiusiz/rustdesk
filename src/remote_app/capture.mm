#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <cmath>
#import "audio_macos.h"

extern "C" bool ra_available() {
    if (@available(macOS 14.0, *)) return true;
    return false;
}

API_AVAILABLE(macos(14.0))
static SCStreamConfiguration *configuration(SCContentFilter *filter, CGRect rect, bool popup, bool audio = false) {
    CGFloat scale = MAX(1, filter.pointPixelScale);
    CGFloat w = rect.size.width, h = rect.size.height;
    if (w < 1 || h < 1 || w > 16384 || h > 16384) return nil;
    SCStreamConfiguration *cfg = [SCStreamConfiguration new];
    const auto width = lround(w * scale), height = lround(h * scale);
    const double limit = popup ? 2097152. : 9437184.;
    // Even a one-pixel reduction makes ScreenCaptureKit resample the whole window.
    // Reserve room for the encoder's edge padding, but capture the native pixels.
    if (!popup && width <= 8192 && height <= 8192 &&
        (width + width % 2) * (height + height % 2) <= limit) {
        cfg.width = width;
        cfg.height = height;
    } else {
        scale = MIN(scale, MIN(8192 / MAX(w, h), sqrt(limit / (w * h))));
        cfg.width = MAX(2, 2 * (int)(w * scale / 2));
        cfg.height = MAX(2, 2 * (int)(h * scale / 2));
    }
    cfg.pixelFormat = kCVPixelFormatType_32BGRA;
    cfg.showsCursor = NO;
    // Menus and sheets have their own surfaces. Including them here can scale
    // the entire window group into both the main stream and the popup snapshot.
    if (@available(macOS 14.2, *)) cfg.includeChildWindows = NO;
    if (audio) {
        cfg.capturesAudio = YES;
        cfg.excludesCurrentProcessAudio = YES;
        cfg.sampleRate = 48000;
        cfg.channelCount = 2;
    }
    cfg.ignoreShadowsSingleWindow = YES;
    // Preserve the window mask until the encoder can extend its actual edge color.
    cfg.shouldBeOpaque = NO;
    cfg.queueDepth = 3;
    cfg.minimumFrameInterval = CMTimeMake(1, 60);
    return cfg;
}

API_AVAILABLE(macos(14.0))
@interface RDAppSurface : NSObject <SCStreamOutput, SCStreamDelegate>
@property SCWindow *window;
@property RDAppAudio *audio;
@property BOOL audioEligible;
@property dispatch_group_t closing;
@property SCStream *stream;
@property (atomic) id latest;
@property (atomic) id previousShot;
@property (atomic) BOOL staticShot;
@property (atomic) BOOL stopped;
@property (atomic) BOOL pending;
@property (atomic) NSTimeInterval lastFrame;
@property NSTimeInterval started;
@property BOOL restarted;
@property BOOL menu;
@property NSTimeInterval dismissUntil;
@property BOOL geometryChanged;
@property CGSize size;
@property CGFloat scale;
@property NSTimeInterval lastShot;
@property NSMutableDictionary<NSNumber *, RDAppSurface *> *popups;
@end

// Only compare single-window snapshots. Retaining a live stream buffer
// here would keep a slot in the WindowServer queue occupied.
static bool unchanged(CVPixelBufferRef a, CVPixelBufferRef b) {
    if (!a || !b || CVPixelBufferGetWidth(a) != CVPixelBufferGetWidth(b) ||
        CVPixelBufferGetHeight(a) != CVPixelBufferGetHeight(b) ||
        CVPixelBufferGetPixelFormatType(a) != kCVPixelFormatType_32BGRA ||
        CVPixelBufferGetPixelFormatType(b) != kCVPixelFormatType_32BGRA ||
        CVPixelBufferLockBaseAddress(a, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return false;
    bool same = false;
    if (CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        auto x = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(a));
        auto y = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(b));
        same = x && y;
        for (size_t row = 0; same && row < CVPixelBufferGetHeight(a); ++row) {
            same = !memcmp(x + row * CVPixelBufferGetBytesPerRow(a), y + row * CVPixelBufferGetBytesPerRow(b),
                           4 * CVPixelBufferGetWidth(a));
        }
        CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    }
    CVPixelBufferUnlockBaseAddress(a, kCVPixelBufferLock_ReadOnly);
    return same;
}

API_AVAILABLE(macos(14.0))
static bool captureDenied(NSError *error) {
    return [error.domain isEqualToString:SCStreamErrorDomain] &&
        (error.code == SCStreamErrorUserDeclined || error.code == SCStreamErrorUserStopped ||
         error.code == SCStreamErrorMissingEntitlements);
}

@implementation RDAppSurface
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    @synchronized(self) {
        if (stream == self.stream) self.stopped = YES;
    }
}
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample
        ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample)) return;
    NSArray *attachments = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, NO);
    NSInteger status = [attachments.firstObject[SCStreamFrameInfoStatus] integerValue];
    if (status != SCFrameStatusComplete && status != SCFrameStatusStarted) return;
    CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample);
    if (!image) return;
    @synchronized(self) {
        if (self.stopped || self.stream != stream) return;
        self.previousShot = nil;
        self.staticShot = NO;
        self.latest = (__bridge id)image;
        self.lastFrame = NSProcessInfo.processInfo.systemUptime;
    }
}
- (void)update:(SCWindow *)window {
    if (!self.window || !CGSizeEqualToSize(self.size, window.frame.size) ||
        ![(self.window.title ?: @"") isEqual:(window.title ?: @"")]) self.geometryChanged = YES;
    self.window = window;
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:window];
    if (self.stream && CGSizeEqualToSize(self.size, window.frame.size) && self.scale == filter.pointPixelScale) return;
    SCStreamConfiguration *cfg = configuration(filter, window.frame, false, self.audio != nil);
    if (!cfg) {
        // Minimize/restore can briefly report an empty frame for a live window.
        if (!self.stream) self.stopped = YES;
        return;
    }
    self.previousShot = nil;
    self.staticShot = NO;
    self.size = window.frame.size;
    self.scale = filter.pointPixelScale;
    self.lastFrame = 0;
    self.started = NSProcessInfo.processInfo.systemUptime;
    if (self.stream) {
        SCStream *stream = self.stream;
        [stream updateConfiguration:cfg completionHandler:^(NSError *error) {
            if (error && self.stream == stream) {
                // A failed resize need not stop the existing stream. Let the next
                // discovery retry only if this is still the requested size.
                if (captureDenied(error)) self.stopped = YES;
                else if (CGSizeEqualToSize(self.size, window.frame.size)) self.scale = 0;
            }
        }];
        return;
    }
    if (!self.popups) self.popups = [NSMutableDictionary dictionary];
    SCStream *stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:self];
    self.stream = stream;
    dispatch_queue_t queue = dispatch_queue_create("com.carriez.rustdesk.app.capture", DISPATCH_QUEUE_SERIAL);
    if (![self.stream addStreamOutput:self type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:nil]) {
        self.stopped = YES;
        return;
    }
    [stream startCaptureWithCompletionHandler:^(NSError *error) {
        if (error && self.stream == stream) self.stopped = YES;
    }];
}
- (void)enableAudio:(BOOL)enabled {
    if (enabled == (self.audio != nil) || !self.stream) return;
    if (enabled) {
        if (!self.audioEligible || !self.lastFrame) return;
        RDAppAudio *audio = [RDAppAudio new];
        if (![audio attach:self.stream pid:self.window.owningApplication.processID]) {
            self.audioEligible = NO;
            return;
        }
        self.audio = audio;
    } else {
        [self.audio stop];
        self.audio = nil;
    }
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:self.window];
    SCStreamConfiguration *cfg = configuration(filter, self.window.frame, false, enabled);
    if (cfg) [self.stream updateConfiguration:cfg completionHandler:nil];
}
- (void)closeStream {
    SCStream *stream;
    @synchronized(self) {
        stream = self.stream;
        self.stream = nil;
    }
    if (!stream) return;
    [self.audio stop];
    self.audio = nil;
    [stream removeStreamOutput:self type:SCStreamOutputTypeScreen error:nil];
    dispatch_group_t group = self.closing;
    dispatch_group_enter(group);
    [stream stopCaptureWithCompletionHandler:^(NSError *) {
        dispatch_group_leave(group);
    }];
}
- (void)snapshot:(SCWindow *)window {
    self.window = window;
    NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
    if (self.pending || self.latest || now - self.lastShot < 0.032) return;
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:window];
    SCStreamConfiguration *cfg = configuration(filter, window.frame, !self.stream);
    if (!cfg) return;
    self.lastShot = now;
    self.pending = YES;
    [SCScreenshotManager captureSampleBufferWithFilter:filter configuration:cfg
        completionHandler:^(CMSampleBufferRef sample, NSError *error) {
            @synchronized(self) {
                if (sample && !error && !self.latest && !self.stopped && self.lastFrame <= now &&
                    CGSizeEqualToSize(self.window.frame.size, window.frame.size)) {
                    auto image = CMSampleBufferGetImageBuffer(sample);
                    self.staticShot = self.stream && image && unchanged((__bridge CVPixelBufferRef)self.previousShot, image);
                    if (image && !self.staticShot) {
                        self.latest = (__bridge id)image;
                        if (self.stream) self.previousShot = self.latest;
                    }
                }
            }
            self.pending = NO;
        }];
}
- (void)recover:(NSTimeInterval)input {
    NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
    NSTimeInterval frame = self.lastFrame;
    // An idle window is a valid stream. Never tear it down merely because
    // input (e.g. moving the pointer) didn't change the window contents.
    if (frame > 0) {
        if (input <= frame || input <= self.lastShot || now - frame < 0.25) return;
    } else {
        if (now - self.started < 0.2) return;
        if (!self.restarted && now - self.started > 1) {
            self.restarted = YES;
            [self closeStream];
            [self update:self.window];
        }
    }
    if (!self.stopped) [self snapshot:self.window];
}
- (void)stop {
    self.stopped = YES;
    [self closeStream];
    self.latest = nil;
    self.previousShot = nil;
}
@end

static id attribute(id element, CFStringRef name) {
    CFTypeRef value = nullptr;
    if (!element || AXUIElementCopyAttributeValue((__bridge AXUIElementRef)element, name, &value) != kAXErrorSuccess)
        return nil;
    return CFBridgingRelease(value);
}

static bool matchesBounds(id element, CGRect bounds, bool padded = false) {
    if (!element) return false;
    NSArray *names = @[(__bridge NSString *)kAXPositionAttribute, (__bridge NSString *)kAXSizeAttribute];
    CFArrayRef values = nullptr;
    AXError error = AXUIElementCopyMultipleAttributeValues((__bridge AXUIElementRef)element,
        (__bridge CFArrayRef)names, kAXCopyMultipleAttributeOptionStopOnError, &values);
    NSArray *pair = CFBridgingRelease(values);
    if (error != kAXErrorSuccess || pair.count != 2) return false;
    id pos = pair[0], size = pair[1];
    CGRect frame;
    return pos && size && CFGetTypeID((__bridge CFTypeRef)pos) == AXValueGetTypeID()
        && CFGetTypeID((__bridge CFTypeRef)size) == AXValueGetTypeID()
        && AXValueGetValue((__bridge AXValueRef)pos, kAXValueTypeCGPoint, &frame.origin)
        && AXValueGetValue((__bridge AXValueRef)size, kAXValueTypeCGSize, &frame.size)
        && fabs(CGRectGetMidX(frame) - CGRectGetMidX(bounds)) < 1.5
        && fabs(CGRectGetMidY(frame) - CGRectGetMidY(bounds)) < 1.5
        && fabs((frame.size.width - bounds.size.width) - (frame.size.height - bounds.size.height)) < 2
        && fabs(frame.size.width - bounds.size.width) < (padded ? 193 : 1.5)
        && frame.size.width <= bounds.size.width + 1;
}

static id appElement(pid_t pid) {
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    AXUIElementSetMessagingTimeout(app, 0.1);
    return CFBridgingRelease(app);
}

API_AVAILABLE(macos(14.0))
static id windowElement(SCWindow *window, id app) {
    id match = nil;
    for (id candidate in attribute(app, kAXWindowsAttribute)) {
        if (!matchesBounds(candidate, window.frame)) continue;
        if (window.title.length && ![window.title isEqual:attribute(candidate, kAXTitleAttribute)]) continue;
        if (match) return nil;
        match = candidate;
    }
    return match;
}

API_AVAILABLE(macos(14.0))
static id rootElement(SCWindow *window, bool raise, bool allowBackground = false) {
    pid_t pid = window.owningApplication.processID;
    id app = appElement(pid);
    id match = windowElement(window, app);
    if (!match) return nil;
    if (raise) {
        NSRunningApplication *running = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
        if (!running.active) [running activateWithOptions:0];
        AXUIElementPerformAction((__bridge AXUIElementRef)match, kAXRaiseAction);
    }
    if (!allowBackground && NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier != pid) return nil;
    id focused = attribute(app, kAXFocusedWindowAttribute);
    if ([match isEqual:focused] || [attribute(focused, kAXParentAttribute) isEqual:match]) return match;
    return nil;
}

// Do not include every window of the foreground PID. Another document may be private.
API_AVAILABLE(macos(14.0))
static bool ownedPopup(SCWindow *window, id root) {
    if (window.windowLayer == 0) {
        for (id sheet in attribute(root, kAXChildrenAttribute)) {
            if ([attribute(sheet, kAXRoleAttribute) isEqual:@"AXSheet"] && matchesBounds(sheet, window.frame, true)) return true;
        }
    }
    CGRect r = window.frame;
    AXUIElementRef hit = nullptr;
    id app = appElement(window.owningApplication.processID);
    if (AXUIElementCopyElementAtPosition((__bridge AXUIElementRef)app, CGRectGetMidX(r),
                                         CGRectGetMidY(r), &hit) != kAXErrorSuccess) return false;
    id item = CFBridgingRelease(hit);
    for (int i = 0; item && i < 12; ++i) {
        NSString *role = attribute(item, kAXRoleAttribute);
        // AppKit can expose only a larger, symmetrically padded menu surface on screen.
        if ([role isEqual:@"AXMenu"] && matchesBounds(item, r,
            window.windowLayer == CGWindowLevelForKey(kCGPopUpMenuWindowLevelKey))) return true;
        if (matchesBounds(item, r) && ([attribute(item, kAXWindowAttribute) isEqual:root]
                                      || [attribute(item, kAXParentAttribute) isEqual:root])) return true;
        if ([role isEqual:@"AXWindow"]) break;
        item = attribute(item, kAXParentAttribute);
    }
    return false;
}

using CatalogItem = void (*)(void *, uint32_t, const char *);
#import "applications.h"

API_AVAILABLE(macos(14.0))
@interface RDAppSession : NSObject
@property (atomic) AppDirectory *scanned;
@property AppDirectory *apps;
@property RDLaunch *launch;
@property (atomic) SCShareableContent *content;
@property (atomic) BOOL updating;
@property NSTimeInterval lastRefresh;
@property NSTimeInterval lastFull;
@property BOOL partial;
@property NSTimeInterval lastInput;
@property (atomic) BOOL failed;
@property SCShareableContent *processed;
@property NSMutableDictionary<NSNumber *, SCWindow *> *catalog;
@property NSMutableDictionary<NSNumber *, RDAppSurface *> *roots;
@property dispatch_group_t closing;
@property NSMutableSet<NSNumber *> *keys;
@property uint32_t focused;
@property int button;
@property CGPoint point;
@property pid_t inputPid;
@property id observer;
@property int lastButton;
@property CGPoint clickPoint;
@property NSTimeInterval lastClick;
@property int clicks;
@property BOOL waitingForUp;
@property BOOL rightClick;
@property uint32_t clickX, clickY, clickMods;
@end

API_AVAILABLE(macos(14.0))
static void windowChanged(AXObserverRef, AXUIElementRef, CFStringRef, void *opaque) {
    RDAppSession *session = (__bridge RDAppSession *)opaque;
    session.lastRefresh = 0;
    session.lastInput = NSProcessInfo.processInfo.systemUptime;
}

@implementation RDAppSession
- (void)refresh:(BOOL)quick {
    if (self.updating) return;
    self.lastRefresh = NSProcessInfo.processInfo.systemUptime;
    self.updating = YES;
    if (!quick) self.lastFull = self.lastRefresh;
    // Check permissions on initial/full discovery, not on every menu animation.
    BOOL checkAccess = !quick || !self.content || !self.roots.count || self.lastRefresh - self.lastFull >= 0.9;
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:quick
        completionHandler:^(SCShareableContent *content, NSError *error) {
            BOOL revoked = captureDenied(error);
            if (checkAccess || error || !content)
                revoked = revoked || !CGPreflightScreenCaptureAccess() || !AXIsProcessTrusted();
            @synchronized(self) {
                if (revoked) {
                    self.failed = YES;
                    self.content = nil;
                } else if (content && !error) {
                    self.failed = NO;
                    self.partial = quick;
                    self.content = content;
                }
                // An interrupted enumeration says nothing about which windows closed.
                self.updating = NO;
            }
        }];
}
- (void)observeWindow {
    AXObserverRef observer = nullptr;
    if (AXObserverCreate(self.inputPid, windowChanged, &observer) != kAXErrorSuccess) return;
    self.observer = CFBridgingRelease(observer);
    id app = appElement(self.inputPid);
    // Electron and AppKit support different subsets. Polling remains the fallback.
    for (NSString *name in @[(__bridge NSString *)kAXMenuOpenedNotification, (__bridge NSString *)kAXMenuClosedNotification,
                             (__bridge NSString *)kAXWindowCreatedNotification, (__bridge NSString *)kAXWindowResizedNotification,
                             (__bridge NSString *)kAXFocusedWindowChangedNotification]) {
        AXObserverAddNotification(observer, (__bridge AXUIElementRef)app, (__bridge CFStringRef)name, (__bridge void *)self);
    }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), AXObserverGetRunLoopSource(observer), kCFRunLoopDefaultMode);
}
- (void)releaseButton {
    if (!self.button) return;
    CGEventRef event = CGEventCreateMouseEvent(nullptr, self.button == 1 ? kCGEventLeftMouseUp :
        self.button == 2 ? kCGEventRightMouseUp : kCGEventOtherMouseUp, self.point,
        (CGMouseButton)(self.button - 1));
    // A PID-only release leaves the HID button pressed after a menu opens or focus changes.
    if (event) { CGEventPost(kCGHIDEventTap, event); CFRelease(event); }
    self.button = 0;
}
- (void)releaseInput {
    if (self.observer) {
        CFRunLoopRemoveSource(CFRunLoopGetCurrent(), AXObserverGetRunLoopSource((__bridge AXObserverRef)self.observer),
                              kCFRunLoopDefaultMode);
        self.observer = nil;
    }
    if (self.inputPid) {
        for (NSNumber *key in self.keys) {
            CGEventRef event = CGEventCreateKeyboardEvent(nullptr, key.unsignedShortValue, false);
            if (event) {
                CGEventSetFlags(event, 0);
                CGEventPostToPid(self.inputPid, event);
                CFRelease(event);
            }
        }
        [self releaseButton];
    }
    [self.keys removeAllObjects];
    self.waitingForUp = self.rightClick = NO;
    self.lastButton = 0;
    self.button = 0;
    self.focused = 0;
    self.inputPid = 0;
}
- (void)dealloc {
    self.launch.cancelled = YES;
    [self releaseInput];
    for (RDAppSurface *root in self.roots.allValues) [root stop];
}
@end

#define SESSION RDAppSession *session = (__bridge RDAppSession *)opaque

extern "C" void *ra_create() {
    @autoreleasepool {
        if (@available(macOS 14.0, *)) {
            if (CGMainDisplayID() == kCGNullDirectDisplay) return nullptr;
            if (!CGPreflightScreenCaptureAccess() || !AXIsProcessTrusted()) return nullptr;
            RDAppSession *s = [RDAppSession new];
            s.roots = [NSMutableDictionary dictionary];
            s.closing = dispatch_group_create();
            s.keys = [NSMutableSet set];
            return (__bridge_retained void *)s;
        }
        return nullptr;
    }
}

extern "C" void ra_destroy(void *opaque) {
    @autoreleasepool {
        if (@available(macOS 14.0, *)) {
            SESSION;
            [session releaseInput];
            for (RDAppSurface *root in session.roots.allValues) [root stop];
            [session.roots removeAllObjects];
            // A short-lived host may exit immediately after this call. Let
            // replayd release stream pipes, outside the input and capture loop.
            dispatch_group_wait(session.closing, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC));
        }
        CFBridgingRelease(opaque);
    }
}

extern "C" API_AVAILABLE(macos(14.0)) void ra_scan(void *opaque, bool grid) {
    @autoreleasepool {
        SESSION;
        session.apps = nil;
        __weak RDAppSession *target = session;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            @autoreleasepool {
                AppDirectory *apps = installedApplications(grid ? 48 : 24);
                target.scanned = apps;
            }
        });
    }
}

using InstalledItem = void (*)(void *, uint64_t, const char *, bool, const uint8_t *, size_t);

extern "C" API_AVAILABLE(macos(14.0)) bool ra_apps(void *opaque, InstalledItem add, void *context) {
    @autoreleasepool {
        SESSION;
        AppDirectory *apps = session.scanned;
        if (!apps) return false;
        session.scanned = nil;
        session.apps = apps;
        NSArray *ordered = [apps keysSortedByValueUsingComparator:^NSComparisonResult(RDInstalledApp *a, RDInstalledApp *b) {
            return [a.name localizedStandardCompare:b.name];
        }];
        for (NSNumber *key in ordered) {
            RDInstalledApp *app = apps[key];
            add(context, key.unsignedLongLongValue, app.name.UTF8String, app.running, (const uint8_t *)app.icon.bytes, app.icon.length);
        }
        return true;
    }
}

using WindowInfo = void (*)(void *, uint64_t, const char *, const uint8_t *, size_t);

extern "C" API_AVAILABLE(macos(14.0)) void ra_window_info(void *opaque, uint32_t wid,
                                                          WindowInfo emit, void *out) {
    @autoreleasepool {
        SESSION;
        SCRunningApplication *owner = session.catalog[@(wid)].owningApplication;
        if (!owner) return;
        NSRunningApplication *process = [NSRunningApplication runningApplicationWithProcessIdentifier:owner.processID];
        NSString *path = process.bundleURL.path;
        for (NSNumber *token in session.apps) {
            RDInstalledApp *app = session.apps[token];
            if ([app.url.path isEqual:path]) {
                emit(out, token.unsignedLongLongValue, owner.applicationName.UTF8String,
                     (const uint8_t *)app.icon.bytes, app.icon.length);
                return;
            }
        }
        NSData *icon = path ? applicationIcon(path, 48) : nil;
        emit(out, 0, owner.applicationName.UTF8String, (const uint8_t *)icon.bytes, icon.length);
    }
}

extern "C" API_AVAILABLE(macos(14.0)) bool ra_launch(void *opaque, uint64_t token) {
    @autoreleasepool {
        SESSION;
        RDInstalledApp *entry = session.apps[@(token)];
        if (!entry || session.failed || !CGPreflightScreenCaptureAccess() || !AXIsProcessTrusted()) return false;
        RDLaunch *launch = [RDLaunch new];
        launch.entry = entry;
        session.launch = launch;
        // Activating an existing app can block while its main thread responds.
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            @autoreleasepool { [launch openApplication:entry]; }
        });
        return true;
    }
}

extern "C" API_AVAILABLE(macos(14.0)) int ra_match(void *opaque, CatalogItem add, void *context) {
    @autoreleasepool {
        SESSION;
        if (session.failed || !session.launch) return -1;
        return [session.launch match:session.processed catalog:session.catalog add:add context:context];
    }
}

extern "C" API_AVAILABLE(macos(14.0)) void ra_cancel(void *opaque) {
    @autoreleasepool {
        SESSION;
        session.launch.cancelled = YES;
        session.launch = nil;
    }
}

extern "C" API_AVAILABLE(macos(14.0)) int ra_list(void *opaque, CatalogItem add, void *context) {
    @autoreleasepool {
        SESSION;
        [session refresh:YES];
        // Active captures already refresh the catalog. F5 must not stall their input/audio.
        if (!session.content || !session.roots.count) {
            for (int i = 0; i < 200 && session.updating; ++i) [NSThread sleepForTimeInterval:0.01];
        }
        SCShareableContent *content = session.content;
        if (!content || session.failed) return -1;
        session.catalog = [NSMutableDictionary dictionary];
        for (SCWindow *w in content.windows) {
            SCRunningApplication *app = w.owningApplication;
            if (!w.isOnScreen || w.windowLayer != 0 || !app || app.processID == getpid()
                || w.frame.size.width < 60 || w.frame.size.height < 40 || !app.applicationName.length) continue;
            NSString *name = w.title.length ? [NSString stringWithFormat:@"%@ — %@", app.applicationName, w.title] : app.applicationName;
            session.catalog[@(w.windowID)] = w;
            add(context, w.windowID, name.UTF8String);
            if (session.catalog.count == 256) break;
        }
        return 0;
    }
}

extern "C" API_AVAILABLE(macos(14.0)) bool ra_open(void *opaque, uint32_t stream, uint32_t wid) {
    @autoreleasepool {
        SESSION;
        SCWindow *window = session.catalog[@(wid)];
        if (!window || session.roots[@(stream)] || session.failed ||
            !CGPreflightScreenCaptureAccess() || !AXIsProcessTrusted()) return false;
        for (RDAppSurface *other in session.roots.allValues)
            if (other.window.windowID == wid) return false;
        RDAppSurface *root = [RDAppSurface new];
        root.closing = session.closing;
        root.audioEligible = independentAudioSource(window.owningApplication);
        [root update:window];
        session.roots[@(stream)] = root;
        return !root.stopped;
    }
}

extern "C" API_AVAILABLE(macos(14.0)) void ra_close(void *opaque, uint32_t stream) {
    @autoreleasepool {
        SESSION;
        if (session.focused == stream) [session releaseInput];
        [session.roots[@(stream)] stop];
        [session.roots removeObjectForKey:@(stream)];
    }
}

extern "C" API_AVAILABLE(macos(14.0)) uint32_t ra_audio_source(void *opaque, uint32_t stream) {
    @autoreleasepool {
        SESSION;
        RDAppSurface *root = session.roots[@(stream)];
        return root.audioEligible && !root.stopped ? root.window.owningApplication.processID : 0;
    }
}

extern "C" API_AVAILABLE(macos(14.0)) bool ra_audio(void *opaque, uint32_t stream, float *data, size_t count) {
    @autoreleasepool {
        SESSION;
        RDAppSurface *root = session.roots[@(stream)];
        if (!data || root.stopped) {
            [root enableAudio:NO];
            return false;
        }
        [root enableAudio:YES];
        return [root.audio read:data count:count];
    }
}

extern "C" API_AVAILABLE(macos(14.0)) bool ra_input(void *, uint32_t, uint32_t, int, uint32_t, uint32_t, int, uint32_t);

extern "C" API_AVAILABLE(macos(14.0)) void ra_refresh(void *opaque) {
    @autoreleasepool {
        SESSION;
        if (session.observer) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, false);
        SCShareableContent *content;
        BOOL partial;
        @synchronized(session) {
            content = session.content;
            partial = session.partial;
        }
        NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
        if (content == session.processed && !session.failed) {
            BOOL active = now - session.lastInput < 0.45;
            double idle = session.observer && !session.launch ? 0.25 : 0.08;
            if (now - session.lastRefresh < (active ? 0.012 : idle)) return;
            // AppKit emits multiple AX notifications during one animation.
            // Avoid queuing more discovery work ahead of the menu screenshot.
            for (RDAppSurface *popup in session.roots[@(session.focused)].popups.allValues) {
                if (popup.pending && now - popup.lastShot < 0.08) return;
            }
            [session refresh:now - session.lastFull < 0.9];
            return;
        }
        if (session.failed) {
            for (RDAppSurface *root in session.roots.allValues) root.stopped = YES;
            return;
        }
        if (content) {
            session.processed = content;
            for (NSNumber *sid in session.roots) {
                RDAppSurface *root = session.roots[sid];
                pid_t pid = root.window.owningApplication.processID;
                SCWindow *current = nil;
                for (SCWindow *w in content.windows) {
                    if (w.windowID == root.window.windowID && w.owningApplication.processID == pid) {
                        current = w;
                        break;
                    }
                }
                // On-screen discovery is faster for menus. Only a full catalog
                // can distinguish a closed window from an occluded one.
                if (!current) {
                    if (session.focused == sid.unsignedIntValue) session.waitingForUp = session.rightClick = NO;
                    if (!partial) root.stopped = YES;
                    continue;
                }
                [root update:current];
                if (session.focused != sid.unsignedIntValue) {
                    [root.popups removeAllObjects];
                    continue;
                }
                id owner = nil;
                NSMutableDictionary *visible = [NSMutableDictionary dictionary];
                for (SCWindow *w in content.windows) {
                    if (!w.isOnScreen || w.owningApplication.processID != pid || w.windowID == current.windowID
                        || w.frame.size.width < 2 || w.frame.size.height < 2) continue;
                    // An already projected document cannot also be a popup.
                    BOOL projected = NO;
                    for (RDAppSurface *other in session.roots.allValues) {
                        if (other.window.windowID == w.windowID) { projected = YES; break; }
                    }
                    if (projected) continue;
                    if (!owner) owner = rootElement(current, false);
                    if (!owner) break;
                    if (!ownedPopup(w, owner)) continue;
                    NSNumber *key = @(w.windowID);
                    RDAppSurface *popup = root.popups[key] ?: [RDAppSurface new];
                    popup.menu = w.windowLayer == CGWindowLevelForKey(kCGPopUpMenuWindowLevelKey);
                    if (now >= popup.dismissUntil) [popup snapshot:w];
                    visible[key] = popup;
                    if (visible.count == 6) break;
                }
                root.popups = visible;
                if (session.waitingForUp || session.rightClick) {
                    if (now - session.lastInput > 0.5 || (!owner && !rootElement(current, false)))
                        session.waitingForUp = session.rightClick = NO;
                }
                if (session.rightClick && !visible.count) {
                    session.rightClick = NO;
                    uint32_t id = sid.unsignedIntValue;
                    if (ra_input(opaque, id, 0, 3, session.clickX, session.clickY, 2, session.clickMods))
                        ra_input(opaque, id, 0, 4, session.clickX, session.clickY, 2, session.clickMods);
                }
            }
        }
    }
}

using Frame = void (*)(void *, const uint8_t *, size_t, uint32_t, uint32_t, int32_t, int32_t, uint32_t, uint32_t);

// Only the caller's thread sees context. The stream retains at most the newest buffer.
extern "C" API_AVAILABLE(macos(14.0)) int ra_take(void *opaque, uint32_t stream, uint32_t surface,
                                                 Frame deliver, void *context) {
    @autoreleasepool {
        SESSION;
        RDAppSurface *root = session.roots[@(stream)];
        RDAppSurface *target = surface ? root.popups[@(surface)] : root;
        if (!target || target.stopped) return -1;
        id image;
        @synchronized(target) {
            image = target.latest;
            target.latest = nil;
        }
        if (!image) {
            if (!surface) {
                NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
                // Reserve the screenshot service for transient windows during
                // menu tracking. Live SCStream frames bypass this path.
                BOOL interactive = !session.focused || session.focused == stream;
                // An app can paint its own menu inside the root (e.g. Electron).
                BOOL popup = session.roots[@(session.focused)].popups.count != 0;
                BOOL opening = session.lastButton == 2 &&
                    now - session.lastClick < (interactive && !popup ? 0.09 : 0.45);
                double interval = interactive ? 0 : 0.25;
                if (root.staticShot && (!interactive || session.lastInput <= root.lastShot))
                    interval = interactive ? 0.4 : 1;
                if (!opening && now - root.lastShot >= interval && (!popup || now - root.lastShot > 0.5))
                    [root recover:interactive ? session.lastInput : 0];
            }
            return 0;
        }
        CVPixelBufferRef buffer = (__bridge CVPixelBufferRef)image;
        if (CVPixelBufferGetPixelFormatType(buffer) != kCVPixelFormatType_32BGRA ||
            CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return 0;
        CGRect r = target.window.frame, b = root.window.frame;
        deliver(context, (const uint8_t *)CVPixelBufferGetBaseAddress(buffer), CVPixelBufferGetBytesPerRow(buffer),
                (uint32_t)CVPixelBufferGetWidth(buffer), (uint32_t)CVPixelBufferGetHeight(buffer),
                lround((r.origin.x - b.origin.x) * 1000 / b.size.width),
                lround((r.origin.y - b.origin.y) * 1000 / b.size.height),
                lround(r.size.width * 1000 / b.size.width), lround(r.size.height * 1000 / b.size.height));
        CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
        return 1;
    }
}

extern "C" API_AVAILABLE(macos(14.0)) int ra_popups(void *opaque, uint32_t stream, uint32_t *ids, int capacity) {
    @autoreleasepool {
        SESSION;
        RDAppSurface *root = session.roots[@(stream)];
        if (!root || root.stopped) return -1;
        int count = 0;
        for (NSNumber *key in root.popups) {
            if (root.popups[key].dismissUntil > NSProcessInfo.processInfo.systemUptime) continue;
            if (count == capacity) break;
            ids[count++] = key.unsignedIntValue;
        }
        return count;
    }
}

// A still window may never send another complete sample after a decoder fallback.
extern "C" API_AVAILABLE(macos(14.0)) void ra_retry(void *opaque, uint32_t stream) {
    @autoreleasepool {
        SESSION;
        RDAppSurface *root = session.roots[@(stream)];
        if (root && !root.stopped) {
            @synchronized(root) { root.previousShot = nil; root.staticShot = NO; }
            root.lastShot = 0;
            [root snapshot:root.window];
        }
    }
}

using Geometry = void (*)(void *, uint32_t, uint32_t, const char *);

extern "C" API_AVAILABLE(macos(14.0)) void ra_geometry(void *opaque, uint32_t stream,
                                                        Geometry emit, void *context) {
    @autoreleasepool {
        SESSION;
        RDAppSurface *root = session.roots[@(stream)];
        if (!root.geometryChanged || root.stopped) return;
        root.geometryChanged = NO;
        NSString *app = root.window.owningApplication.applicationName;
        NSString *title = root.window.title;
        NSString *name = title.length ? [NSString stringWithFormat:@"%@ — %@", app, title] : app;
        emit(context, lround(root.size.width), lround(root.size.height), name.UTF8String);
    }
}

extern "C" API_AVAILABLE(macos(14.0)) bool ra_resize(void *opaque, uint32_t stream, uint32_t w, uint32_t h) {
    @autoreleasepool {
        SESSION;
        RDAppSurface *root = session.roots[@(stream)];
        if (!root || root.stopped || session.focused != stream || w < 60 || h < 40 || w > 8192 || h > 8192) return false;
        id window = windowElement(root.window, appElement(root.window.owningApplication.processID));
        if (!window || [attribute(window, kAXMinimizedAttribute) boolValue]) return false;
        AXUIElementRef ax = (__bridge AXUIElementRef)window;
        Boolean settable = false;
        if (AXUIElementIsAttributeSettable(ax, kAXSizeAttribute, &settable) != kAXErrorSuccess || !settable) return false;
        CGSize size = CGSizeMake(w, h);
        AXValueRef value = AXValueCreate(kAXValueTypeCGSize, &size);
        if (!value) return false;
        AXError result = AXUIElementSetAttributeValue(ax, kAXSizeAttribute, value);
        CFRelease(value);
        session.lastRefresh = 0;
        return result == kAXErrorSuccess;
    }
}

extern "C" API_AVAILABLE(macos(14.0)) bool ra_text(void *opaque, uint32_t stream, const uint16_t *text, size_t n) {
    @autoreleasepool {
        SESSION;
        RDAppSurface *root = session.roots[@(stream)];
        if (!n || n > 256 || !root || root.stopped || session.focused != stream ||
            !rootElement(root.window, false, true)) return false;
        CGEventRef down = CGEventCreateKeyboardEvent(nullptr, 0, true);
        CGEventRef up = CGEventCreateKeyboardEvent(nullptr, 0, false);
        if (down && up) {
            CGEventSetFlags(down, 0);
            CGEventSetFlags(up, 0);
            CGEventKeyboardSetUnicodeString(down, n, text);
            CGEventPostToPid(session.inputPid, down);
            CGEventPostToPid(session.inputPid, up);
        }
        if (down) CFRelease(down);
        if (up) CFRelease(up);
        return down && up;
    }
}

static bool mouseHitsWindow(CGPoint point, CGWindowID window) {
    // Quartz uses the top left of the primary screen, AppKit the bottom left.
    NSPoint location = NSMakePoint(point.x, CGDisplayBounds(CGMainDisplayID()).size.height - point.y);
    return [NSWindow windowNumberAtPoint:location belowWindowWithWindowNumber:0] == window;
}

static bool selectsMenuItem(pid_t pid, CGPoint point) {
    id app = appElement(pid);
    AXUIElementRef element = nullptr;
    if (AXUIElementCopyElementAtPosition((__bridge AXUIElementRef)app, point.x, point.y,
                                         &element) != kAXErrorSuccess) return false;
    id hit = CFBridgingRelease(element);
    return [attribute(hit, kAXRoleAttribute) isEqual:@"AXMenuItem"] &&
        [attribute(hit, kAXEnabledAttribute) boolValue] && ![attribute(hit, kAXChildrenAttribute) count];
}

extern "C" API_AVAILABLE(macos(14.0)) bool ra_input(void *opaque, uint32_t stream, uint32_t surface,
        int kind, uint32_t x, uint32_t y, int code, uint32_t mods) {
    @autoreleasepool {
        SESSION;
        RDAppSurface *root = session.roots[@(stream)];
        RDAppSurface *target = surface ? root.popups[@(surface)] : root;
        if (!root || root.stopped) return false;
        if (!target || target.dismissUntil > NSProcessInfo.processInfo.systemUptime) {
            if (kind == 4 && session.focused == stream && session.button == code) [session releaseButton];
            return false;
        }
        // During AppKit's dismissal animation a second right click is swallowed.
        // Hold only a complete, stationary click on the same focused document.
        if ((session.waitingForUp || session.rightClick) && session.focused == stream && !surface) {
            CGSize size = root.window.frame.size;
            // Allow ordinary pointer jitter in window points, independent of Retina scale.
            bool stationary = hypot((double(x) - session.clickX) * size.width,
                                    (double(y) - session.clickY) * size.height) <= 3 * 65535;
            if (stationary && kind == 2) return true;
            if (session.waitingForUp && kind == 4 && code == 2) {
                session.waitingForUp = NO;
                session.rightClick = stationary && session.clickMods == mods;
                return true;
            }
        }
        session.waitingForUp = session.rightClick = NO;
        if (kind == 1) {
            if (session.focused == stream) [session releaseInput];
            return true;
        }
        session.lastInput = NSProcessInfo.processInfo.systemUptime;
        if (kind == 0) {
            [session releaseInput];
            session.focused = stream;
            session.inputPid = root.window.owningApplication.processID;
            [session observeWindow];
            // AppKit needs a key window for commands that open sheets.
            return rootElement(root.window, true) != nil;
        }
        if (session.focused != stream) return false;
        if (kind == 3 && code == 2 && !surface && !session.button) {
            for (RDAppSurface *popup in root.popups.allValues) {
                if (popup.dismissUntil > session.lastInput) {
                    session.waitingForUp = YES;
                    session.clickX = x;
                    session.clickY = y;
                    session.clickMods = mods;
                    return true;
                }
            }
        }
        CGEventRef event = nullptr;
        CGRect r = target.window.frame;
        CGPoint point = CGPointMake(r.origin.x + (r.size.width - 1) * x / 65535.,
                                    r.origin.y + (r.size.height - 1) * y / 65535.);
        if (kind == 6 || kind == 7) {
            if (code < 0 || code > 127) return false;
            // A key-down may have opened a sheet. Let its matching release reach
            // the same process while AppKit is transferring focus to the sheet.
            bool finishingKey = kind == 7 && [session.keys containsObject:@(code)];
            if (!finishingKey && !rootElement(root.window, false, true)) return false;
            if (kind == 6) [session.keys addObject:@(code)];
            else [session.keys removeObject:@(code)];
            event = CGEventCreateKeyboardEvent(nullptr, code, kind == 6);
        } else if (kind == 5 || kind == 8) {
            int delta = MAX(-30, MIN(30, code));
            event = CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitLine, 2,
                                                  kind == 5 ? delta : 0, kind == 8 ? -delta : 0);
            if (event) CGEventSetLocation(event, point);
        } else {
            if ((kind == 3 || kind == 4) && (code < 1 || code > 3)) return false;
            int button = kind == 2 ? session.button : code;
            CGEventType types[][3] = {
                {kCGEventMouseMoved, kCGEventMouseMoved, kCGEventMouseMoved},
                {kCGEventLeftMouseDragged, kCGEventLeftMouseDown, kCGEventLeftMouseUp},
                {kCGEventRightMouseDragged, kCGEventRightMouseDown, kCGEventRightMouseUp},
                {kCGEventOtherMouseDragged, kCGEventOtherMouseDown, kCGEventOtherMouseUp}
            };
            if (kind < 2 || kind > 4) return false;
            event = CGEventCreateMouseEvent(nullptr, types[button][kind - 2], point,
                                           (CGMouseButton)MAX(0, button - 1));
        }
        if (!event) return false;
        CGEventFlags flags = 0;
        if (mods & 1) flags |= kCGEventFlagMaskShift;
        if (mods & 2) flags |= kCGEventFlagMaskControl;
        if (mods & 4) flags |= kCGEventFlagMaskAlternate;
        if (mods & 8) flags |= kCGEventFlagMaskCommand;
        CGEventSetFlags(event, flags);
        if ((kind >= 2 && kind <= 5) || kind == 8) {
            if (kind == 4 && session.button != code) { CFRelease(event); return false; }
            // AX is only a hint for early dismissal, never a prerequisite for a click.
            bool selected = target.menu && kind == 4 && code == 1 && selectsMenuItem(session.inputPid, point);
            CGWindowID window = target.window.windowID;
            bool hit = mouseHitsWindow(point, window);
            if (kind == 3 && !surface && (!hit ||
                NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier != session.inputPid)) {
                rootElement(root.window, true);
                hit = mouseHitsWindow(point, window);
            }
            // A menu can cover the original point between down and up. Finish
            // that press at its last verified location, never at an unrelated point.
            if (!hit && kind != 4) { CFRelease(event); return false; }
            if (!hit) CGEventSetLocation(event, session.point);
            if (kind == 3) {
                if (session.button) [session releaseButton];
                NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
                bool repeat = session.lastButton == code && now - session.lastClick < NSEvent.doubleClickInterval &&
                    hypot(point.x - session.clickPoint.x, point.y - session.clickPoint.y) < 4;
                session.clicks = repeat ? session.clicks + 1 : 1;
                session.lastClick = now;
                session.clickPoint = point;
                session.lastButton = session.button = code;
            }
            if (kind == 3 || (kind == 2 && session.button)) session.point = point;
            if (kind == 3 || kind == 4) {
                CGEventSetIntegerValueField(event, kCGMouseEventClickState, session.clicks);
                session.lastRefresh = 0;
            }
            if (kind == 4) session.button = 0;
            CGEventPost(kCGHIDEventTap, event);
            if (hit && selected) {
                // AppKit keeps a selected menu on screen during its dismissal
                // animation. A cancelled click is reconciled by the next live shot.
                for (RDAppSurface *popup in root.popups.allValues) {
                    if (popup.menu) popup.dismissUntil = session.lastInput + 0.5;
                }
            }
            if (kind == 3 || kind == 4) [session refresh:YES];
        } else {
            CGEventPostToPid(session.inputPid, event);
        }
        CFRelease(event);
        return true;
    }
}
