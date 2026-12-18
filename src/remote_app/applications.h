#import <sys/stat.h>

// Only launch in the signed-in user's GUI session, never as a privileged service.
static bool consoleUser() {
    struct stat console{};
    return geteuid() != 0 && stat("/dev/console", &console) == 0 && console.st_uid == geteuid();
}

@interface RDInstalledApp : NSObject
@property NSURL *url;
@property NSString *identifier;
@property NSString *name;
@property id fileID;
@property id executableID;
@property NSData *icon;
@property BOOL running;
@end

@implementation RDInstalledApp
@end

static id fileIdentity(NSURL *url) {
    id value = nil;
    [url getResourceValue:&value forKey:NSURLFileResourceIdentifierKey error:nil];
    return value;
}

static RDInstalledApp *readApplication(NSURL *url) {
    if (![url.path isEqual:url.URLByResolvingSymlinksInPath.path]) return nil;
    NSURL *contents = [url URLByAppendingPathComponent:@"Contents"];
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfURL:
        [contents URLByAppendingPathComponent:@"Info.plist"] error:nil];
    NSString *identifier = info[@"CFBundleIdentifier"];
    NSString *binary = info[@"CFBundleExecutable"];
    if (![identifier isKindOfClass:NSString.class] || !identifier.length ||
        [identifier isEqual:NSBundle.mainBundle.bundleIdentifier] ||
        ![info[@"CFBundlePackageType"] isEqual:@"APPL"] ||
        ![binary isKindOfClass:NSString.class] || !binary.length || [binary containsString:@"/"] ||
        [binary isEqual:@"."] || [binary isEqual:@".."]) return nil;
    for (NSString *key in @[@"LSUIElement", @"LSBackgroundOnly"]) {
        id flag = info[key];
        if (flag && (![flag respondsToSelector:@selector(boolValue)] || [flag boolValue])) return nil;
    }
    NSURL *exe = [[contents URLByAppendingPathComponent:@"MacOS"] URLByAppendingPathComponent:binary];
    if (![exe.URLByResolvingSymlinksInPath.path hasPrefix:[url.path stringByAppendingString:@"/"]] ||
        ![NSFileManager.defaultManager isExecutableFileAtPath:exe.path]) return nil;
    RDInstalledApp *entry = [RDInstalledApp new];
    entry.url = url;
    entry.identifier = identifier;
    entry.fileID = fileIdentity(url);
    entry.executableID = fileIdentity(exe);
    return entry.fileID && entry.executableID ? entry : nil;
}

static NSData *applicationIcon(NSString *path, int side) {
    NSImage *image = [NSWorkspace.sharedWorkspace iconForFile:path];
    NSRect rect = NSMakeRect(0, 0, side, side);
    CGImageRef icon = [image CGImageForProposedRect:&rect context:nil hints:nil];
    if (!icon) return nil;
    NSMutableData *data = [NSMutableData dataWithLength:side * side * 4];
    CGColorSpaceRef color = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(data.mutableBytes, side, side, 8, side * 4, color,
        (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(color);
    if (!ctx) return nil;
    CGContextDrawImage(ctx, rect, icon);
    CGContextRelease(ctx);
    return data;
}

using AppDirectory = NSDictionary<NSNumber *, RDInstalledApp *>;

static AppDirectory *installedApplications(int side) {
    if (!consoleUser()) return @{};
    NSFileManager *fm = NSFileManager.defaultManager;
    NSMutableDictionary *apps = [NSMutableDictionary dictionary];
    NSMutableSet *running = [NSMutableSet set];
    for (NSRunningApplication *app in NSWorkspace.sharedWorkspace.runningApplications)
        if (app.bundleURL) [running addObject:app.bundleURL.path];
    for (NSString *root in @[@"/Applications", @"/System/Applications",
                              [NSHomeDirectory() stringByAppendingPathComponent:@"Applications"]]) {
        NSURL *base = [NSURL fileURLWithPath:root isDirectory:YES];
        if (![base.URLByResolvingSymlinksInPath.path isEqual:root]) continue;
        NSDirectoryEnumerator *items = [fm enumeratorAtURL:base includingPropertiesForKeys:nil
            options:NSDirectoryEnumerationSkipsHiddenFiles | NSDirectoryEnumerationSkipsPackageDescendants
            errorHandler:nil];
        for (NSURL *url in items) {
            @autoreleasepool {
                if (items.level >= 4) [items skipDescendants];
                if (![url.pathExtension.lowercaseString isEqual:@"app"]) continue;
                [items skipDescendants];
                RDInstalledApp *entry = readApplication(url);
                if (!entry) continue;
                NSString *name = [fm displayNameAtPath:url.path];
                entry.name = [name.pathExtension.lowercaseString isEqual:@"app"] ? name.stringByDeletingPathExtension : name;
                if (!entry.name.length) continue;
                entry.icon = applicationIcon(url.path, side);
                entry.running = [running containsObject:url.path];
                uint64_t token;
                do { arc4random_buf(&token, sizeof(token)); } while (!token || apps[@(token)]);
                apps[@(token)] = entry;
                if (apps.count >= 512) return apps;
            }
        }
    }
    return apps;
}

@interface RDLaunch : NSObject
@property (atomic) NSRunningApplication *process;
@property (atomic) BOOL failed;
@property (atomic) BOOL cancelled;
@property RDInstalledApp *entry;
@property NSSet<NSNumber *> *candidates;
@property NSTimeInterval stableSince;
@end

@implementation RDLaunch
- (void)openApplication:(RDInstalledApp *)entry {
    if (self.cancelled) return;
    // Re-read using a fresh URL so Foundation cannot reuse cached file identities.
    RDInstalledApp *current = readApplication([NSURL fileURLWithPath:entry.url.path isDirectory:YES]);
    if (![current.fileID isEqual:entry.fileID] || ![current.executableID isEqual:entry.executableID] ||
        ![current.identifier isEqual:entry.identifier] || !consoleUser() ||
        !CGPreflightScreenCaptureAccess() || !AXIsProcessTrusted()) {
        self.failed = YES;
        return;
    }
    for (NSRunningApplication *app in [NSRunningApplication runningApplicationsWithBundleIdentifier:entry.identifier]) {
        if (![app.bundleURL.path isEqual:entry.url.path] || app.terminated) continue;
        NSArray *windows = attribute(appElement(app.processIdentifier), kAXWindowsAttribute);
        if (!windows.count) break;
        if (self.cancelled) return;
        if (app.hidden) [app unhide];
        if (windows.count == 1 && [attribute(windows.firstObject, kAXMinimizedAttribute) boolValue])
            AXUIElementSetAttributeValue((__bridge AXUIElementRef)windows.firstObject,
                                         kAXMinimizedAttribute, kCFBooleanFalse);
        if (!app.active) [app activateWithOptions:0];
        self.process = app;
        return;
    }
    if (self.cancelled) return;
    NSWorkspaceOpenConfiguration *config = NSWorkspaceOpenConfiguration.configuration;
    config.allowsRunningApplicationSubstitution = NO;
    config.promptsUserIfNeeded = NO;
    config.createsNewApplicationInstance = NO;
    config.activates = YES;
    [NSWorkspace.sharedWorkspace openApplicationAtURL:entry.url configuration:config
        completionHandler:^(NSRunningApplication *app, NSError *error) {
            if (error || !app || ![app.bundleIdentifier isEqual:entry.identifier] ||
                ![app.bundleURL.path isEqual:entry.url.path]) self.failed = YES;
            else self.process = app;
        }];
}

- (int)match:(SCShareableContent *)content catalog:(NSMutableDictionary *)catalog
         add:(CatalogItem)add context:(void *)context API_AVAILABLE(macos(14.0)) {
    NSRunningApplication *app = self.process;
    if (self.failed || app.terminated || !consoleUser()) return -1;
    // finishedLaunching can remain stale in a capture service without an AppKit event loop.
    if (!app || !content) return 0;
    NSMutableDictionary<NSNumber *, SCWindow *> *matches = [NSMutableDictionary dictionary];
    BOOL untitled = NO;
    for (SCWindow *w in content.windows) {
        SCRunningApplication *owner = w.owningApplication;
        if (!w.isOnScreen || w.windowLayer != 0 || w.frame.size.width < 60 || w.frame.size.height < 40 ||
            owner.processID != app.processIdentifier || ![owner.bundleIdentifier isEqual:self.entry.identifier]) continue;
        matches[@(w.windowID)] = w;
        if (!w.title.length) untitled = YES;
        if (matches.count >= 256) break;
    }
    // Let splash screens disappear and restored document windows settle before auto-selection.
    NSSet *ids = [NSSet setWithArray:matches.allKeys];
    NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
    if (![ids isEqual:self.candidates]) {
        self.candidates = ids;
        self.stableSince = now;
    }
    if (!ids.count || now - self.stableSince < (untitled ? 2.5 : 0.8)) return 0;
    for (NSNumber *key in matches) {
        SCWindow *w = matches[key];
        NSString *name = w.title.length ? [NSString stringWithFormat:@"%@ — %@", self.entry.name, w.title] : self.entry.name;
        catalog[key] = w;
        add(context, w.windowID, name.UTF8String);
    }
    return 1;
}
@end
