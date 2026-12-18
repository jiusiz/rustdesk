// Standalone macOS 14+ preview. See docs/remote-app.md for the compile command.
#include <algorithm>
#import "../src/remote_app/capture.mm"

@interface Preview : NSObject <NSApplicationDelegate>
@property void *capture;
@property NSWindow *window;
@property NSPopUpButton *picker;
@property NSImageView *video;
@property NSMutableDictionary<NSNumber *, NSImageView *> *popups;
@property BOOL playing;
@end

static void addItem(void *context, uint32_t id, const char *label) {
    NSPopUpButton *picker = (__bridge NSPopUpButton *)context;
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:[NSString stringWithUTF8String:label]
                                                action:nil keyEquivalent:@""];
    item.tag = id;
    [picker.menu addItem:item];
}

static void drawFrame(void *context, const uint8_t *data, size_t stride, uint32_t w, uint32_t h,
                      int32_t left, int32_t top, uint32_t dx, uint32_t dy) {
    NSImageView *view = (__bridge NSImageView *)context;
    NSBitmapImageRep *image = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr
        pixelsWide:w pixelsHigh:h bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
        colorSpaceName:NSDeviceRGBColorSpace
        bitmapFormat:NSBitmapFormatAlphaFirst | NSBitmapFormatThirtyTwoBitLittleEndian
        bytesPerRow:w * 4 bitsPerPixel:32];
    if (!image) return;
    for (size_t y = 0; y < h; ++y) memcpy(image.bitmapData + y * w * 4, data + y * stride, w * 4);
    NSImage *output = [[NSImage alloc] initWithSize:NSMakeSize(w, h)];
    [output addRepresentation:image];
    view.image = output;
    Preview *preview = (Preview *)NSApp.delegate;
    NSRect r = preview.video.frame;
    if (view == preview.video) {
        CGFloat scale = MIN(900. / w, 580. / h);
        view.frame = NSMakeRect((980 - w * scale) / 2, (640 - h * scale) / 2, w * scale, h * scale);
    } else {
        view.frame = NSMakeRect(r.origin.x + r.size.width * left / 1000.,
                                NSMaxY(r) - r.size.height * (top + (double)dy) / 1000.,
                                r.size.width * dx / 1000., r.size.height * dy / 1000.);
    }
}

@implementation Preview
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender { return YES; }
- (void)applicationWillTerminate:(NSNotification *)note {
    if (self.capture) ra_destroy(self.capture);
}

- (void)selectWindow:(id)sender {
    if (self.playing) ra_close(self.capture, 1);
    self.playing = NO;
    self.video.image = nil;
    for (NSImageView *view in self.popups.allValues) [view removeFromSuperview];
    [self.popups removeAllObjects];
    if (!self.picker.selectedItem || !self.picker.selectedTag) {
        [self.picker removeAllItems];
        [self.picker addItemWithTitle:@"Refresh Mac windows"];
        if (ra_list(self.capture, addItem, (__bridge void *)self.picker) < 0)
            self.window.title = @"Cannot list Mac windows";
        return;
    }
    if (!ra_open(self.capture, 1, (uint32_t)self.picker.selectedTag)) {
        self.window.title = @"Cannot open window";
        return;
    }
    self.playing = YES;
    self.window.title = @"RemoteApp preview — interact with the original Mac window";
    ra_input(self.capture, 1, 0, 0, 0, 0, 0, 0);
}

- (void)tick:(NSTimer *)timer {
    if (!self.playing) return;
    ra_refresh(self.capture);
    uint32_t ids[6];
    int count = ra_popups(self.capture, 1, ids, 6);
    if (count < 0 || ra_take(self.capture, 1, 0, drawFrame, (__bridge void *)self.video) < 0) {
        [self.picker selectItemAtIndex:0];
        [self selectWindow:nil];
        return;
    }
    for (NSNumber *key in self.popups.allKeys) {
        if (std::find(ids, ids + count, key.unsignedIntValue) != ids + count) continue;
        [self.popups[key] removeFromSuperview];
        [self.popups removeObjectForKey:key];
    }
    for (int i = 0; i < count; ++i) {
        NSNumber *key = @(ids[i]);
        NSImageView *view = self.popups[key];
        if (!view) {
            view = [NSImageView new];
            view.imageScaling = NSImageScaleAxesIndependently;
            [self.window.contentView addSubview:view];
            self.popups[key] = view;
        }
        ra_take(self.capture, 1, ids[i], drawFrame, (__bridge void *)view);
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    self.capture = ra_create();
    if (!self.capture) {
        fprintf(stderr, "Screen Recording and Accessibility are required for this preview.\n");
        [NSApp terminate:nil];
        return;
    }
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(100, 100, 980, 700)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
        backing:NSBackingStoreBuffered defer:NO];
    self.window.title = @"RemoteApp preview";
    self.window.releasedWhenClosed = NO;
    self.picker = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(24, 650, 932, 32) pullsDown:NO];
    self.picker.target = self;
    self.picker.action = @selector(selectWindow:);
    self.video = [NSImageView new];
    self.video.imageScaling = NSImageScaleAxesIndependently;
    self.popups = [NSMutableDictionary dictionary];
    [self.window.contentView addSubview:self.video];
    [self.window.contentView addSubview:self.picker];
    [self selectWindow:nil];
    [self.window makeKeyAndOrderFront:nil];
    [NSTimer scheduledTimerWithTimeInterval:1./60 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
}
@end

int main() {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        __attribute__((objc_precise_lifetime)) Preview *preview = [Preview new];
        NSApp.delegate = preview;
        [NSApp run];
    }
}
