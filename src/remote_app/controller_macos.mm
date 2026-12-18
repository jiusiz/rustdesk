#import <AppKit/AppKit.h>
#import <IOKit/hidsystem/IOLLEvent.h>
#import <QuartzCore/QuartzCore.h>
#include <algorithm>
#include <cmath>
#include <deque>
#include <mutex>
#include <string>

// One native controller thread per connection. AppKit objects stay on the main queue.
struct RDInput {
    uint32_t stream = 0, surface = 0;
    int kind = 0;
    uint32_t x = 0, y = 0;
    int code = 0;
    uint32_t modifiers = 0;
};
struct RDQueued {
    RDInput event;
    std::u16string text;
};
struct RDInbox {
    std::mutex lock;
    std::deque<RDQueued> pending;
    std::u16string current;
    void post(RDInput e, NSString *text = nil) {
        std::lock_guard<std::mutex> guard(lock);
        if (e.kind == 2 && !pending.empty()) {
            auto &last = pending.back().event;
            if (last.kind == 2 && last.stream == e.stream && last.surface == e.surface) {
                last = e;
                return;
            }
        }
        if (pending.size() >= 256) {
            pending.clear();
            e = {0, 0, 9};
        }
        RDQueued item{e, {}};
        if (text.length) {
            item.text.resize(text.length);
            [text getCharacters:(unichar *)item.text.data() range:NSMakeRange(0, text.length)];
        }
        pending.push_back(std::move(item));
    }
};
static thread_local RDInbox inbox;
static thread_local void *owner;
static void onMain(dispatch_block_t block) {
    if (NSThread.isMainThread)
        block();
    else
        dispatch_sync(dispatch_get_main_queue(), block);
}
static NSString *label(const unichar *s) {
    size_t length = 0;
    while (s[length])
        ++length;
    return [NSString stringWithCharacters:s length:length];
}
static id image(const void *data, size_t w, size_t h) {
    NSData *copy = [NSData dataWithBytes:data length:w * h * 4];
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)copy);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGImageRef bitmap = CGImageCreate(
        w, h, 8, 32, w * 4, space, (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little,
        provider, nullptr, true, kCGRenderingIntentDefault);
    CGColorSpaceRelease(space);
    CGDataProviderRelease(provider);
    return CFBridgingRelease(bitmap);
}
@interface RDChoice : NSObject
@property NSString *name, *title;
@property uint32_t windowID;
@property uint64_t token;
@property NSImage *icon;
@property BOOL running;
@end
@implementation RDChoice
@end

@interface RDGridHeader : NSView <NSCollectionViewElement>
@property NSTextField *label;
@end
@implementation RDGridHeader
- (instancetype)initWithFrame:(NSRect)frame {
    if ((self = [super initWithFrame:frame])) {
        _label = [NSTextField labelWithString:@""];
        _label.font = [NSFont systemFontOfSize:13 weight:NSFontWeightSemibold];
        _label.textColor = NSColor.secondaryLabelColor;
        [self addSubview:_label];
    }
    return self;
}
- (void)layout {
    [super layout];
    self.label.frame = NSInsetRect(self.bounds, 12, 6);
}
@end

@interface RDGridItem : NSCollectionViewItem
@property NSTextField *detail;
@end
@implementation RDGridItem
- (void)loadView {
    self.view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 114, 100)];
    self.view.wantsLayer = YES;
    self.view.layer.cornerRadius = 12;
    NSImageView *icon = [[NSImageView alloc] initWithFrame:NSMakeRect(33, 45, 48, 48)];
    icon.imageScaling = NSImageScaleProportionallyUpOrDown;
    [self.view addSubview:icon];
    self.imageView = icon;
    NSTextField *name = [NSTextField labelWithString:@""];
    name.font = [NSFont systemFontOfSize:12 weight:NSFontWeightMedium];
    name.frame = NSMakeRect(4, 24, 106, 17);
    [self.view addSubview:name];
    self.textField = name;
    self.detail = [NSTextField labelWithString:@""];
    self.detail.font = [NSFont systemFontOfSize:11];
    self.detail.textColor = NSColor.secondaryLabelColor;
    self.detail.frame = NSMakeRect(4, 7, 106, 16);
    [self.view addSubview:self.detail];
    for (NSTextField *field in @[ name, self.detail ]) {
        field.alignment = NSTextAlignmentCenter;
        field.lineBreakMode = NSLineBreakByTruncatingMiddle;
    }
}
- (void)setSelected:(BOOL)selected {
    [super setSelected:selected];
    self.view.layer.backgroundColor = selected ? [NSColor.controlAccentColor colorWithAlphaComponent:0.16].CGColor : nullptr;
    self.view.layer.borderWidth = selected ? 1 : 0;
    self.view.layer.borderColor = [NSColor.controlAccentColor colorWithAlphaComponent:0.55].CGColor;
}
@end

@class RDViewer;
@interface RDCanvas : NSView <NSTextInputClient>
@property(weak) RDViewer *viewer;
@property uint32_t stream, surface;
@property NSSize pixels, points;
@property NSRect placement;
@property NSMutableSet<NSNumber *> *held;
@property NSString *composition;
@property CGFloat wheelX, wheelY;
@property NSTrackingArea *tracking;
- (NSRect)viewport;
- (void)syncModifiers:(NSEvent *)event;
@end
@interface RDViewer
    : NSObject <NSWindowDelegate, NSCollectionViewDelegate, NSCollectionViewDataSource, NSSearchFieldDelegate>
@property RDInbox *events;
@property id shortcutMonitor;
@property NSWindow *picker;
@property NSSearchField *search;
@property NSCollectionView *grid;
@property NSTextField *footer;
@property BOOL standalone;
@property NSMutableArray<RDChoice *> *choices;
@property NSArray<NSArray<RDChoice *> *> *sections;
@property NSMutableDictionary<NSNumber *, NSString *> *titles;
@property NSMutableDictionary<NSNumber *, NSWindow *> *views;
@property NSArray<NSString *> *states;
@property BOOL translate, control;
@property NSString *controlTitle, *translateTitle;
- (void)layoutPopups:(uint32_t)stream;
- (void)openChoice;
- (void)configure:(NSWindow *)window;
@end

static NSNumber *key(uint32_t stream, uint32_t surface = 0) {
    return @(((uint64_t)stream << 32) | surface);
}
static uint32_t modifiers(NSEvent *e) {
    auto flags = e.modifierFlags;
    return (flags & NSEventModifierFlagShift ? 1 : 0) | (flags & NSEventModifierFlagControl ? 2 : 0) |
           (flags & NSEventModifierFlagOption ? 4 : 0) | (flags & NSEventModifierFlagCommand ? 8 : 0);
}

@implementation RDCanvas
- (BOOL)isFlipped {
    return YES;
}
- (BOOL)acceptsFirstResponder {
    return YES;
}
- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    return YES;
}
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (self.tracking) [self removeTrackingArea:self.tracking];
    self.tracking = [[NSTrackingArea alloc]
        initWithRect:NSZeroRect
             options:NSTrackingInVisibleRect | NSTrackingMouseMoved | NSTrackingActiveInActiveApp
               owner:self
            userInfo:nil];
    [self addTrackingArea:self.tracking];
}
- (NSRect)viewport {
    NSSize p = self.pixels, b = self.bounds.size;
    if (self.surface || !p.width || !p.height) return self.bounds;
    CGFloat scale = MIN(b.width / p.width, b.height / p.height);
    return NSMakeRect((b.width - p.width * scale) / 2, (b.height - p.height * scale) / 2, p.width * scale,
                      p.height * scale);
}
- (void)pointer:(NSEvent *)event kind:(int)kind code:(int)code {
    if (!self.pixels.width || !self.pixels.height) return;
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    NSRect r = self.viewport;
    if (!r.size.width || !r.size.height) return;
    if (!NSPointInRect(pt, r) && kind != 4 && !(kind == 2 && NSEvent.pressedMouseButtons)) return;
    if (kind == 3 || kind == 5 || kind == 13) {
        RDCanvas *root = self.surface ? (RDCanvas *)self.window.parentWindow.contentView : self;
        [root syncModifiers:event];
    }
    auto norm = [](CGFloat n, CGFloat span) {
        return (uint32_t)lround(std::clamp(n / span, 0., 1.) * 65535);
    };
    self.viewer.events->post({self.stream, self.surface, kind, norm(pt.x - r.origin.x, r.size.width),
                              norm(pt.y - r.origin.y, r.size.height), code, modifiers(event)});
}
- (void)mouseDown:(NSEvent *)e {
    [self pointer:e kind:3 code:1];
}
- (void)mouseUp:(NSEvent *)e {
    [self pointer:e kind:4 code:1];
}
- (void)rightMouseDown:(NSEvent *)e {
    [self pointer:e kind:3 code:2];
}
- (void)rightMouseUp:(NSEvent *)e {
    [self pointer:e kind:4 code:2];
}
- (void)otherMouseDown:(NSEvent *)e {
    [self pointer:e kind:3 code:3];
}
- (void)otherMouseUp:(NSEvent *)e {
    [self pointer:e kind:4 code:3];
}
- (void)mouseMoved:(NSEvent *)e {
    [self pointer:e kind:2 code:0];
}
- (void)mouseDragged:(NSEvent *)e {
    [self mouseMoved:e];
}
- (void)rightMouseDragged:(NSEvent *)e {
    [self mouseMoved:e];
}
- (void)otherMouseDragged:(NSEvent *)e {
    [self mouseMoved:e];
}
- (void)scrollWheel:(NSEvent *)e {
    CGFloat unit = e.hasPreciseScrollingDeltas ? 12 : 1;
    self.wheelX -= e.scrollingDeltaX / unit;
    self.wheelY += e.scrollingDeltaY / unit;
    if (int x = (int)self.wheelX) {
        self.wheelX -= x;
        [self pointer:e kind:13 code:x];
    }
    if (int y = (int)self.wheelY) {
        self.wheelY -= y;
        [self pointer:e kind:5 code:y];
    }
}
- (void)physical:(unsigned short)keyCode down:(BOOL)down event:(NSEvent *)e {
    NSNumber *code = @(keyCode);
    if (down)
        [self.held addObject:code];
    else if ([self.held containsObject:code])
        [self.held removeObject:code];
    else
        return;
    self.viewer.events->post({self.stream, 0, down ? 6 : 7, 0, 0, keyCode, modifiers(e)});
}
- (void)syncModifiers:(NSEvent *)event {
    // A modifier may have been pressed or released while a different window
    // had focus. Use the native side bits when available, including both shifts.
    static constexpr struct {
        unsigned short left, right;
        NSUInteger leftMask, rightMask, family;
    } keys[] = {
        {56, 60, NX_DEVICELSHIFTKEYMASK, NX_DEVICERSHIFTKEYMASK, NSEventModifierFlagShift},
        {59, 62, NX_DEVICELCTLKEYMASK, NX_DEVICERCTLKEYMASK, NSEventModifierFlagControl},
        {58, 61, NX_DEVICELALTKEYMASK, NX_DEVICERALTKEYMASK, NSEventModifierFlagOption},
        {55, 54, NX_DEVICELCMDKEYMASK, NX_DEVICERCMDKEYMASK, NSEventModifierFlagCommand},
    };
    NSUInteger flags = event.modifierFlags;
    for (const auto &k : keys) {
        bool heldLeft = [self.held containsObject:@(k.left)];
        bool heldRight = [self.held containsObject:@(k.right)];
        bool left = flags & k.leftMask, right = flags & k.rightMask;
        if (!left && !right && (flags & k.family)) {
            right = heldRight || (event.type == NSEventTypeFlagsChanged && event.keyCode == k.right);
            left = !right;
        }
        if (left != heldLeft) [self physical:k.left down:left event:event];
        if (right != heldRight) [self physical:k.right down:right event:event];
    }
}
- (BOOL)performKeyEquivalent:(NSEvent *)event {
    if (event.type != NSEventTypeKeyDown || !self.window.keyWindow) return NO;
    if (event.modifierFlags & NSEventModifierFlagCommand) {
        if (event.keyCode == 13 && (modifiers(event) == 8)) {
            [self.window performClose:nil];
            return YES;
        }
        [self syncModifiers:event];
        [self physical:event.keyCode down:YES event:event];
        return YES;
    }
    return NO;
}
- (void)flagsChanged:(NSEvent *)e {
    if (e.keyCode == 57) {
        [self physical:e.keyCode down:YES event:e];
        [self physical:e.keyCode down:NO event:e];
    } else if (e.keyCode >= 54 && e.keyCode <= 62) {
        [self syncModifiers:e];
    }
}
- (void)keyDown:(NSEvent *)e {
    [self syncModifiers:e];
    if (self.viewer.translate && !(modifiers(e) & ~1u))
        [self interpretKeyEvents:@[ e ]];
    else
        [self physical:e.keyCode down:YES event:e];
}
- (void)keyUp:(NSEvent *)e {
    [self physical:e.keyCode down:NO event:e];
}
- (void)doCommandBySelector:(SEL)selector {
    NSEvent *e = NSApp.currentEvent;
    if (e.type == NSEventTypeKeyDown) [self physical:e.keyCode down:YES event:e];
}
- (BOOL)hasMarkedText {
    return self.composition.length > 0;
}
- (NSRange)markedRange {
    return self.hasMarkedText ? NSMakeRange(0, self.composition.length) : NSMakeRange(NSNotFound, 0);
}
- (NSRange)selectedRange {
    return NSMakeRange(self.composition.length, 0);
}
- (void)setMarkedText:(id)s selectedRange:(NSRange)range replacementRange:(NSRange)replace {
    self.composition = [s isKindOfClass:NSString.class] ? s : [s string];
}
- (void)unmarkText {
    self.composition = nil;
}
- (void)insertText:(id)value replacementRange:(NSRange)range {
    NSString *s = [value isKindOfClass:NSString.class] ? value : [value string];
    [self unmarkText];
    for (NSUInteger i = 0; i < s.length;) {
        NSUInteger n = MIN(256, s.length - i);
        if (n == 256 && CFStringIsSurrogateHighCharacter([s characterAtIndex:i + n - 1])) --n;
        self.viewer.events->post({self.stream, 0, 15}, [s substringWithRange:NSMakeRange(i, n)]);
        i += n;
    }
}
- (NSArray *)validAttributesForMarkedText {
    return @[];
}
- (NSAttributedString *)attributedSubstringForProposedRange:(NSRange)r actualRange:(NSRangePointer)a {
    return nil;
}
- (NSUInteger)characterIndexForPoint:(NSPoint)p {
    return NSNotFound;
}
- (NSRect)firstRectForCharacterRange:(NSRange)r actualRange:(NSRangePointer)a {
    NSPoint p = self.window.mouseLocationOutsideOfEventStream;
    return [self.window convertRectToScreen:NSMakeRect(p.x, p.y, 1, 16)];
}
@end

@implementation RDViewer
- (NSInteger)numberOfSectionsInCollectionView:(NSCollectionView *)grid {
    return self.sections.count;
}
- (NSInteger)collectionView:(NSCollectionView *)grid numberOfItemsInSection:(NSInteger)section {
    return self.sections[section].count;
}
- (NSView *)collectionView:(NSCollectionView *)grid viewForSupplementaryElementOfKind:(NSString *)kind
                atIndexPath:(NSIndexPath *)path {
    RDGridHeader *header = (RDGridHeader *)[grid makeSupplementaryViewOfKind:kind
        withIdentifier:@"header" forIndexPath:path];
    NSArray<RDChoice *> *group = self.sections[path.section];
    header.label.stringValue = [NSString stringWithFormat:@"%@   %lu",
        self.states[group.firstObject.windowID ? 0 : 2], (unsigned long)group.count];
    return header;
}
- (NSCollectionViewItem *)collectionView:(NSCollectionView *)grid itemForRepresentedObjectAtIndexPath:(NSIndexPath *)path {
    RDGridItem *cell = (RDGridItem *)[grid makeItemWithIdentifier:@"choice" forIndexPath:path];
    RDChoice *c = self.sections[path.section][path.item];
    cell.textField.stringValue = c.name;
    NSString *prefix = [c.name stringByAppendingString:@" — "];
    NSString *detail = [c.title hasPrefix:prefix] ? [c.title substringFromIndex:prefix.length] : c.title;
    cell.detail.stringValue = c.windowID ? ([detail isEqual:c.name] ? @"" : detail)
                                         : (c.running ? self.states[1] : @"");
    cell.imageView.image = c.icon ?: [NSImage imageNamed:c.windowID ? NSImageNameMultipleDocuments : NSImageNameApplicationIcon];
    cell.view.toolTip = c.windowID ? c.title : c.name;
    [cell.view setAccessibilityLabel:cell.view.toolTip];
    return cell;
}
- (void)filter {
    NSString *query = self.search.stringValue;
    NSMutableArray *windows = [NSMutableArray array], *apps = [NSMutableArray array];
    for (RDChoice *c in self.choices) {
        if (query.length && ![c.name localizedCaseInsensitiveContainsString:query] &&
            ![c.title localizedCaseInsensitiveContainsString:query]) continue;
        [(c.windowID ? windows : apps) addObject:c];
    }
    NSMutableArray *groups = [NSMutableArray array];
    if (windows.count) [groups addObject:windows];
    if (apps.count) [groups addObject:apps];
    self.sections = groups;
    [self.grid reloadData];
    [self.grid deselectAll:nil];
    if (groups.count) {
        NSIndexPath *first = [NSIndexPath indexPathForItem:0 inSection:0];
        self.grid.selectionIndexPaths = [NSSet setWithObject:first];
    }
    [self.grid scrollPoint:NSZeroPoint];
}
- (void)controlTextDidChange:(NSNotification *)notification {
    [self filter];
}
- (BOOL)control:(NSControl *)control textView:(NSTextView *)textView doCommandBySelector:(SEL)command {
    if (textView.hasMarkedText) return NO;
    if (command == @selector(insertNewline:))
        [self openChoice];
    else if (command == @selector(moveDown:) || command == @selector(moveUp:))
        [self.picker makeFirstResponder:self.grid];
    else return NO;
    return YES;
}
- (void)doubleClick:(NSClickGestureRecognizer *)gesture {
    NSPoint p = [gesture locationInView:self.grid];
    NSIndexPath *path = [self.grid indexPathForItemAtPoint:p];
    if (!path) return;
    self.grid.selectionIndexPaths = [NSSet setWithObject:path];
    [self openChoice];
}
- (void)openChoice {
    NSIndexPath *path = self.grid.selectionIndexPaths.anyObject;
    if (!path || (NSUInteger)path.section >= self.sections.count || (NSUInteger)path.item >= self.sections[path.section].count) return;
    RDChoice *c = self.sections[path.section][path.item];
    if (c.windowID)
        self.events->post({0, 0, 8, c.windowID});
    else
        self.events->post({0, 0, 12, (uint32_t)c.token, (uint32_t)(c.token >> 32)});
}
- (void)action:(id)sender {
    self.events->post({0, 0, (int)[sender tag]});
}
- (void)configure:(NSWindow *)window {
    if (window.titlebarAccessoryViewControllers.count)
        [window removeTitlebarAccessoryViewControllerAtIndex:0];
    NSPopUpButton *button = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(0, 0, 56, 24) pullsDown:YES];
    [button addItemWithTitle:@"•••"];
    for (NSInteger tag : {11, 17, 18}) {
        NSString *title = tag == 11 ? self.states.lastObject : tag == 17 ? self.controlTitle : self.translateTitle;
        if (!title.length) continue;
        [button addItemWithTitle:title];
        NSMenuItem *item = button.lastItem;
        item.tag = tag;
        item.target = self;
        item.action = @selector(action:);
        item.state = ((item.tag == 17 && self.control) || (item.tag == 18 && self.translate))
                         ? NSControlStateValueOn
                         : NSControlStateValueOff;
    }
    NSTitlebarAccessoryViewController *accessory = [NSTitlebarAccessoryViewController new];
    accessory.layoutAttribute = NSLayoutAttributeRight;
    accessory.view = button;
    [window addTitlebarAccessoryViewController:accessory];
}
- (BOOL)windowShouldClose:(NSWindow *)window {
    if (window == self.picker) {
        [window orderOut:nil];
        self.events->post({0, 0, self.standalone ? 9 : 10});
    } else {
        RDCanvas *canvas = (RDCanvas *)window.contentView;
        self.events->post({canvas.stream, 0, 9});
    }
    return NO;
}
- (void)windowDidBecomeKey:(NSNotification *)note {
    if (note.object == self.picker) return;
    RDCanvas *v = (RDCanvas *)[note.object contentView];
    if (!v.surface) self.events->post({v.stream, 0, 0});
}
- (void)windowDidResignKey:(NSNotification *)note {
    if (note.object == self.picker) return;
    RDCanvas *v = (RDCanvas *)[note.object contentView];
    [v.held removeAllObjects];
    [v.inputContext discardMarkedText];
    [v unmarkText];
    if (!v.surface) self.events->post({v.stream, 0, 1});
}
- (void)windowDidResize:(NSNotification *)note {
    NSWindow *window = note.object;
    if (window == self.picker) return;
    RDCanvas *v = (RDCanvas *)window.contentView;
    if (!v.surface) [self layoutPopups:v.stream];
}
- (void)windowDidEndLiveResize:(NSNotification *)note {
    if (note.object == self.picker) return;
    RDCanvas *v = (RDCanvas *)[note.object contentView];
    NSSize size = v.bounds.size;
    if (!v.surface && v.points.width)
        self.events->post({v.stream, 0, 14, (uint32_t)lround(size.width), (uint32_t)lround(size.height)});
}
- (void)windowDidEnterFullScreen:(NSNotification *)n {
    [self windowDidEndLiveResize:n];
}
- (void)windowDidExitFullScreen:(NSNotification *)n {
    [self windowDidEndLiveResize:n];
}
- (void)layoutPopups:(uint32_t)stream {
    NSWindow *root = self.views[key(stream)];
    RDCanvas *canvas = (RDCanvas *)root.contentView;
    if (!canvas) return;
    NSRect frame = canvas.viewport;
    for (NSWindow *w in self.views.allValues) {
        RDCanvas *v = (RDCanvas *)w.contentView;
        if (v.stream != stream || !v.surface) continue;
        NSRect b = v.placement;
        NSRect place = NSMakeRect(frame.origin.x + b.origin.x * frame.size.width,
                                  frame.origin.y + b.origin.y * frame.size.height,
                                  b.size.width * frame.size.width, b.size.height * frame.size.height);
        NSRect screen = [root convertRectToScreen:[canvas convertRect:place toView:nil]];
        [w setFrame:screen display:YES];
    }
}
@end

#define VIEWER RDViewer *ui = (__bridge RDViewer *)owner

@interface RDChooserWindow : NSWindow
@end
@implementation RDChooserWindow
- (void)sendEvent:(NSEvent *)event {
    if (event.type == NSEventTypeKeyDown && ![(NSTextView *)[self fieldEditor:NO
                                                                    forObject:nil] hasMarkedText]) {
        RDViewer *ui = (RDViewer *)self.delegate;
        if (event.keyCode == 96 || (event.keyCode == 15 && modifiers(event) == 8)) {
            ui.events->post({0, 0, 11});
            return;
        }
        if (event.keyCode == 53) {
            if (ui.search.stringValue.length) {
                ui.search.stringValue = @"";
                [ui filter];
            }
            ui.events->post({0, 0, 10});
            return;
        }
        if (self.firstResponder == ui.grid && (event.keyCode == 36 || event.keyCode == 76)) {
            [ui openChoice];
            return;
        }
    }
    [super sendEvent:event];
}
@end

extern "C" bool ra_win_begin(const unichar *search, const unichar *window, const unichar *running,
                             const unichar *installed, bool standalone) {
    RDInbox *queue = &inbox;
    __block void *retained = nullptr;
    onMain(^{
        if (!NSApp) return;
        RDViewer *ui = [RDViewer new];
        ui.events = queue;
        ui.standalone = standalone;
        // AppKit can consume key-up before the window sees it for Command shortcuts.
        // RDCanvas releases only keys that it actually forwarded.
        __weak RDViewer *viewer = ui;
        ui.shortcutMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyUp
            handler:^NSEvent *(NSEvent *e) {
                NSWindow *w = e.window;
                if ((e.modifierFlags & NSEventModifierFlagCommand) && w.keyWindow &&
                    w.delegate == viewer && [w.contentView isKindOfClass:RDCanvas.class])
                    [w.contentView keyUp:e];
                return e;
            }];
        ui.titles = [NSMutableDictionary dictionary];
        ui.choices = [NSMutableArray array];
        ui.views = [NSMutableDictionary dictionary];
        ui.states = @[ label(window), label(running), label(installed), label(search) ];
        ui.picker =
            [[RDChooserWindow alloc] initWithContentRect:NSMakeRect(0, 0, 772, 520)
                                               styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                         NSWindowStyleMaskResizable
                                                 backing:NSBackingStoreBuffered
                                                   defer:NO];
        ui.picker.releasedWhenClosed = NO;
        ui.picker.delegate = ui;
        ui.picker.contentMinSize = NSMakeSize(380, 230);
        ui.picker.title = @"RustDesk RemoteApp";
        ui.search = [[NSSearchField alloc] initWithFrame:NSMakeRect(18, 466, 692, 34)];
        ui.search.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
        ui.search.controlSize = NSControlSizeLarge;
        ui.search.font = [NSFont systemFontOfSize:16];
        ui.search.placeholderString = label(search);
        ui.search.delegate = ui;
        [ui.picker.contentView addSubview:ui.search];
        NSButton *refresh = [NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:@"arrow.clockwise"
            accessibilityDescription:@"F5"] target:ui action:@selector(action:)];
        refresh.tag = 11;
        refresh.frame = NSMakeRect(718, 465, 36, 36);
        refresh.bezelStyle = NSBezelStyleCircular;
        refresh.toolTip = @"⌘R  /  F5";
        refresh.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
        [ui.picker.contentView addSubview:refresh];
        NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(10, 38, 752, 412)];
        scroll.hasVerticalScroller = YES;
        scroll.drawsBackground = NO;
        scroll.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        NSCollectionViewFlowLayout *layout = [NSCollectionViewFlowLayout new];
        layout.itemSize = NSMakeSize(114, 100);
        layout.minimumInteritemSpacing = 6;
        layout.minimumLineSpacing = 6;
        layout.sectionInset = NSEdgeInsetsMake(4, 8, 12, 8);
        layout.headerReferenceSize = NSMakeSize(1, 30);
        ui.grid = [[NSCollectionView alloc] initWithFrame:scroll.bounds];
        ui.grid.autoresizingMask = NSViewWidthSizable;
        ui.grid.collectionViewLayout = layout;
        ui.grid.backgroundColors = @[ NSColor.clearColor ];
        ui.grid.selectable = YES;
        ui.grid.allowsMultipleSelection = NO;
        [ui.grid registerClass:RDGridItem.class forItemWithIdentifier:@"choice"];
        [ui.grid registerClass:RDGridHeader.class forSupplementaryViewOfKind:NSCollectionElementKindSectionHeader
               withIdentifier:@"header"];
        ui.grid.delegate = ui;
        ui.grid.dataSource = ui;
        NSClickGestureRecognizer *click = [[NSClickGestureRecognizer alloc] initWithTarget:ui action:@selector(doubleClick:)];
        click.numberOfClicksRequired = 2;
        [ui.grid addGestureRecognizer:click];
        scroll.documentView = ui.grid;
        [ui.picker.contentView addSubview:scroll];
        ui.footer = [NSTextField labelWithString:@""];
        ui.footer.frame = NSMakeRect(20, 11, 732, 18);
        ui.footer.autoresizingMask = NSViewWidthSizable;
        ui.footer.font = [NSFont systemFontOfSize:12];
        ui.footer.textColor = NSColor.secondaryLabelColor;
        [ui.picker.contentView addSubview:ui.footer];
        CGFloat available = NSHeight(ui.picker.screen.visibleFrame) - NSHeight(ui.picker.frame);
        if (available > 0) [ui.picker setContentSize:NSMakeSize(772, 520 + MIN(90, available))];
        [ui.picker center];
        retained = (__bridge_retained void *)ui;
    });
    owner = retained;
    return owner != nullptr;
}

extern "C" bool ra_win_poll(RDInput *out) {
    std::lock_guard<std::mutex> guard(inbox.lock);
    if (inbox.pending.empty()) return false;
    *out = inbox.pending.front().event;
    inbox.current = std::move(inbox.pending.front().text);
    inbox.pending.pop_front();
    return true;
}
extern "C" size_t ra_win_text(unichar *out, size_t capacity) {
    if (inbox.current.size() > capacity) return 0;
    memcpy(out, inbox.current.data(), inbox.current.size() * 2);
    return inbox.current.size();
}
extern "C" void ra_win_catalog(const unichar *title) {
    VIEWER;
    onMain(^{
        [ui.choices removeAllObjects];
        [ui.titles removeAllObjects];
        ui.search.stringValue = @"";
        [ui filter];
        ui.footer.stringValue = label(title);
        [ui.picker makeKeyAndOrderFront:nil];
        [ui.picker makeFirstResponder:ui.search];
    });
}
extern "C" void ra_win_notice(const unichar *title) {
    VIEWER;
    onMain(^{
        ui.footer.stringValue = label(title);
    });
}
extern "C" void ra_win_show() {
    VIEWER;
    onMain(^{
        [ui.picker makeKeyAndOrderFront:nil];
        [ui.picker makeFirstResponder:ui.search];
    });
}
extern "C" void ra_win_auto(uint32_t wid, const unichar *title) {
    VIEWER;
    onMain(^{
        ui.titles[@(wid)] = label(title);
        ui.events->post({0, 0, 8, wid});
    });
}
extern "C" void ra_win_choice(uint32_t wid, uint64_t token, const unichar *name, const unichar *title,
                              const uint8_t *icon, uint32_t side, bool running) {
    VIEWER;
    onMain(^{
        RDChoice *choice = [RDChoice new];
        choice.name = label(name);
        choice.title = label(title);
        choice.windowID = wid;
        if (wid) ui.titles[@(wid)] = choice.title;
        choice.token = token;
        choice.running = running;
        if (icon && (side == 24 || side == 48))
            choice.icon = [[NSImage alloc] initWithCGImage:(__bridge CGImageRef)image(icon, side, side)
                                                      size:NSMakeSize(48, 48)];
        [ui.choices addObject:choice];
    });
}
extern "C" void ra_win_fill() {
    VIEWER;
    onMain(^{
        [ui filter];
    });
}
extern "C" void ra_win_options(bool nativeKeys, bool, bool control, bool translate, const unichar *,
                               const unichar *controlLabel, const unichar *translateLabel) {
    VIEWER;
    onMain(^{
        ui.control = control;
        ui.translate = translate;
        ui.controlTitle = nativeKeys ? @"" : label(controlLabel);
        ui.translateTitle = label(translateLabel);
        for (NSWindow *w in ui.views.allValues)
            if (!w.parentWindow) [ui configure:w];
    });
}
extern "C" void ra_win_activate(uint32_t stream) {
    VIEWER;
    onMain(^{
        [ui.views[key(stream)] makeKeyAndOrderFront:nil];
    });
}

static NSWindow *makeWindow(RDViewer *ui, uint32_t stream, uint32_t surface) {
    NSWindow *w;
    if (surface) {
        w = [[NSPanel alloc]
            initWithContentRect:NSMakeRect(0, 0, 1, 1)
                      styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                        backing:NSBackingStoreBuffered
                          defer:NO];
        w.opaque = NO;
        w.backgroundColor = NSColor.clearColor;
        w.hasShadow = NO;
    } else {
        w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 920, 610)
                                        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
        w.backgroundColor = NSColor.blackColor;
        w.contentMinSize = NSMakeSize(120, 80);
        [ui configure:w];
        [w center];
    }
    w.releasedWhenClosed = NO;
    RDCanvas *v = [[RDCanvas alloc] initWithFrame:w.contentView.bounds];
    v.viewer = ui;
    v.stream = stream;
    v.surface = surface;
    v.held = [NSMutableSet set];
    v.layer = [CALayer layer];
    v.wantsLayer = YES;
    v.layer.contentsGravity = surface ? kCAGravityResize : kCAGravityResizeAspect;
    v.layer.contentsScale = w.backingScaleFactor;
    w.contentView = v;
    w.delegate = ui;
    w.acceptsMouseMovedEvents = YES;
    ui.views[key(stream, surface)] = w;
    if (surface) [ui.views[key(stream)] addChildWindow:w ordered:NSWindowAbove];
    return w;
}
extern "C" bool ra_win_open(uint32_t stream, uint32_t wid) {
    VIEWER;
    __block BOOL opened = NO;
    onMain(^{
        if (!ui.titles[@(wid)] || ui.views[key(stream)]) return;
        NSWindow *w = makeWindow(ui, stream, 0);
        w.title = [@"RustDesk  |  " stringByAppendingString:ui.titles[@(wid)]];
        [w makeFirstResponder:w.contentView];
        [w makeKeyAndOrderFront:nil];
        opened = w != nil;
    });
    return opened;
}
extern "C" void ra_win_geometry(uint32_t stream, uint32_t width, uint32_t height, const unichar *title) {
    VIEWER;
    onMain(^{
        NSWindow *w = ui.views[key(stream)];
        RDCanvas *v = (RDCanvas *)w.contentView;
        w.title = [@"RustDesk  |  " stringByAppendingString:label(title)];
        NSSize size = NSMakeSize(width, height);
        if (!w || NSEqualSizes(v.points, size)) return;
        v.points = size;
        if (w.inLiveResize || (w.styleMask & NSWindowStyleMaskFullScreen)) return;
        NSRect area = (w.screen ?: NSScreen.mainScreen).visibleFrame;
        NSRect frame = [w frameRectForContentRect:NSMakeRect(0, 0, width, height)];
        frame.size.width = MIN(frame.size.width, area.size.width);
        frame.size.height = MIN(frame.size.height, area.size.height);
        frame.origin = NSMakePoint(NSMinX(w.frame), NSMaxY(w.frame) - frame.size.height);
        [w setFrame:[w constrainFrameRect:frame toScreen:w.screen] display:YES];
    });
}
extern "C" bool ra_win_draw(uint32_t stream, uint32_t surface, const void *pixels, int width, int height,
                            int left, int top, int dx, int dy) {
    @autoreleasepool {
        VIEWER;
        id bitmap = image(pixels, width, height);
        if (!bitmap) return false;
        __block BOOL drawn = NO;
        onMain(^{
            if (!ui.views[key(stream)]) return;
            NSWindow *w = ui.views[key(stream, surface)] ?: makeWindow(ui, stream, surface);
            RDCanvas *v = (RDCanvas *)w.contentView;
            BOOL changed = v.pixels.width != width || v.pixels.height != height;
            v.pixels = NSMakeSize(width, height);
            v.placement = NSMakeRect(left / 1000., top / 1000., dx / 1000., dy / 1000.);
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            v.layer.contentsScale = w.backingScaleFactor;
            v.layer.contents = bitmap;
            if (changed || surface) [ui layoutPopups:stream];
            if (surface && !w.visible) [w orderFront:nil];
            [CATransaction commit];
            drawn = YES;
        });
        return drawn;
    }
}
extern "C" void ra_win_close(uint32_t stream, uint32_t surface) {
    VIEWER;
    onMain(^{
        for (NSNumber *k in ui.views.allKeys) {
            uint64_t id64 = k.unsignedLongLongValue;
            if (stream && ((id64 >> 32) != stream || (surface && (uint32_t)id64 != surface))) continue;
            NSWindow *w = ui.views[k];
            w.delegate = nil;
            [w.parentWindow removeChildWindow:w];
            [w close];
            [ui.views removeObjectForKey:k];
        }
    });
}
extern "C" void ra_win_end() {
    if (!owner) return;
    ra_win_close(0, 0);
    void *retained = owner;
    owner = nullptr;
    onMain(^{
        RDViewer *ui = CFBridgingRelease(retained);
        if (ui.shortcutMonitor) [NSEvent removeMonitor:ui.shortcutMonitor];
        ui.picker.delegate = nil;
        [ui.picker close];
    });
}
