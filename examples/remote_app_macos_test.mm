// Standalone macOS regression test. See docs/remote-app.md for the compile command.
#import "../src/remote_app/capture.mm"
#import <QuartzCore/QuartzCore.h>
#include <cassert>

static NSWindow *panel(NSRect frame, NSColor *color) {
    NSWindow *w = [[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskBorderless
                                               backing:NSBackingStoreBuffered defer:NO];
    w.level = NSFloatingWindowLevel;
    w.backgroundColor = color;
    w.hasShadow = NO;
    [w orderFrontRegardless];
    [w display];
    return w;
}

static void checkFrame(SCWindow *window, bool popup) {
    RDAppSurface *surface = [RDAppSurface new];
    surface.closing = dispatch_group_create();
    if (popup) [surface snapshot:window];
    else [surface update:window];
    for (int i = 0; i < 200 && !surface.latest; ++i)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    __attribute__((objc_precise_lifetime)) id image = surface.latest;
    assert(image);
    CVPixelBufferRef b = (__bridge CVPixelBufferRef)image;
    CVReturn status = CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    assert(status == kCVReturnSuccess);
    const auto *bytes = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(b));
    for (size_t y = 4; y < CVPixelBufferGetHeight(b); y += 8) {
        for (size_t x = 4; x < CVPixelBufferGetWidth(b); x += 8) {
            const auto *pixel = bytes + y * CVPixelBufferGetBytesPerRow(b) + 4 * x;
            assert(pixel[3] == 255 && pixel[popup ? 1 : 2] > 180 && pixel[popup ? 2 : 1] < 70);
        }
    }
    CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    [surface stop];
}

int main() {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
        NSWindow *main = panel(NSMakeRect(180, 190, 420, 260), NSColor.redColor);
        NSWindow *menu = panel(NSMakeRect(140, 140, 160, 180), NSColor.greenColor);
        [main addChildWindow:menu ordered:NSWindowAbove];
        [CATransaction flush];

        __block SCShareableContent *list = nil;
        dispatch_semaphore_t ready = dispatch_semaphore_create(0);
        [SCShareableContent getCurrentProcessShareableContentWithCompletionHandler:
            ^(SCShareableContent *content, NSError *) {
                list = content;
                dispatch_semaphore_signal(ready);
            }];
        if (dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC))) return 1;
        SCWindow *root = nil, *child = nil;
        for (SCWindow *w in list.windows) {
            if (w.windowID == main.windowNumber) root = w;
            if (w.windowID == menu.windowNumber) child = w;
        }
        assert(root && child);
        main.title = @"Changed since the last window list";
        CGPoint clear = CGPointMake(CGRectGetMidX(root.frame), CGRectGetMidY(root.frame));
        CGRect overlap = CGRectIntersection(root.frame, child.frame);
        CGPoint covered = CGPointMake(CGRectGetMidX(overlap), CGRectGetMidY(overlap));
        assert(mouseHitsWindow(clear, root.windowID));
        assert(!mouseHitsWindow(covered, root.windowID));
        assert(mouseHitsWindow(covered, child.windowID));
        checkFrame(root, false);
        checkFrame(child, true);
    }
}
