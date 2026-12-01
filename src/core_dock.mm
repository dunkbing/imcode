#include "core_dock.hpp"
#include "core_server.hpp"
#import <Cocoa/Cocoa.h>
#include <thread>

static std::filesystem::path gDir;

@interface CoreDockDelegate : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property(strong) NSStatusItem* item;
@property(strong) NSMenuItem* head;
@end

@implementation CoreDockDelegate
- (void)installItem:(NSData*)icon {
    self.item = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
    NSImage* image = icon.length ? [[NSImage alloc] initWithData:icon] : nil;
    if (image) {
        [image setTemplate:YES]; // drawn from the alpha, like the app's own tray
        image.size = NSMakeSize(18, 18);
        self.item.button.image = image;
    } else {
        self.item.button.title = @"ImCode";
    }
    NSMenu* menu = [[NSMenu alloc] init];
    menu.delegate = self;
    self.head = [menu addItemWithTitle:@"Running in Background" action:nil keyEquivalent:@""];
    self.head.enabled = NO;
    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* open = [menu addItemWithTitle:@"Open ImCode" action:@selector(openWindow:) keyEquivalent:@""];
    open.target = self;
    NSMenuItem* stop = [menu addItemWithTitle:@"Quit ImCode" action:@selector(stopCore:) keyEquivalent:@""];
    stop.target = self;
    self.item.menu = menu;
    self.item.visible = CoreServer::clients() == 0;
}
- (void)menuNeedsUpdate:(NSMenu*)menu {
    const int working = CoreServer::working();
    self.head.title = working > 0 ? [NSString stringWithFormat:@"Running in Background, %d thread%s working", working, working == 1 ? "" : "s"] : @"Running in Background";
}
// shown only while no window is attached: with one, the app's own tray (when kept running) is the only icon
- (void)refresh {
    const bool want = CoreServer::clients() == 0;
    if (self.item.visible != want) {
        self.item.visible = want;
    }
}
- (void)openWindow:(id)sender {
    CoreServer::launchWindow(gDir);
}
- (void)stopCore:(id)sender {
    const int working = CoreServer::working();
    if (working == 0) {
        CoreServer::requestStop();
        return;
    }
    [NSApp activateIgnoringOtherApps:YES]; // an accessory app is not frontmost: the alert would hide
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = @"Stop running in the background?";
    alert.informativeText = [NSString stringWithFormat:@"%d thread%s still working. Stopping ends %s.", working, working == 1 ? " is" : "s are", working == 1 ? "it" : "them"];
    [alert addButtonWithTitle:@"Stop"];
    [alert addButtonWithTitle:@"Cancel"];
    if ([alert runModal] == NSAlertFirstButtonReturn) {
        CoreServer::requestStop();
    }
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)app {
    CoreServer::requestStop(); // the server thread saves and exits the process
    return NSTerminateCancel;
}
@end

namespace CoreDock {
    int run(const std::filesystem::path& dir, const uint8_t* icon, size_t iconSize) {
        gDir = dir;
        @autoreleasepool {
            NSApplication* app = [NSApplication sharedApplication];
            static CoreDockDelegate* delegate = [[CoreDockDelegate alloc] init];
            app.delegate = delegate;
            [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
            // the server on its own thread; when it returns the process is done
            std::thread([dir] {
                const int rc = CoreServer::run(dir);
                std::exit(rc);
            }).detach();
            [delegate installItem:icon ? [NSData dataWithBytes:icon length:iconSize] : nil];
            [NSTimer scheduledTimerWithTimeInterval:0.5 repeats:YES block:^(NSTimer*) { [delegate refresh]; }]; // item only while no window is attached
            [app run];
        }
        return 0;
    }
} // namespace CoreDock

namespace CoreDock {
    bool launchBundled(const std::filesystem::path& dir, bool asCore) {
        @autoreleasepool {
            NSString* bundle = NSBundle.mainBundle.bundlePath;
            if (![bundle hasSuffix:@".app"]) {
                return false;
            }
            NSWorkspaceOpenConfiguration* config = [NSWorkspaceOpenConfiguration configuration];
            config.arguments = asCore ? @[ @"--core" ] : @[];
            config.environment = @{@"IMCODE_DATA_DIR" : [NSString stringWithUTF8String:dir.c_str()]};
            config.createsNewApplicationInstance = YES; // the window is already running as the app
            config.activates = !asCore;
            [NSWorkspace.sharedWorkspace openApplicationAtURL:[NSURL fileURLWithPath:bundle] configuration:config completionHandler:nil];
        }
        return true;
    }
} // namespace CoreDock
