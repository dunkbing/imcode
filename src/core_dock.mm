#include "core_dock.hpp"
#include "core_server.hpp"
#import <Cocoa/Cocoa.h>
#include <thread>

static std::filesystem::path gDir;

@interface CoreDockDelegate : NSObject <NSApplicationDelegate>
@end

@implementation CoreDockDelegate
- (NSMenu*)applicationDockMenu:(NSApplication*)app {
    NSMenu* menu = [[NSMenu alloc] init];
    NSMenuItem* head = [menu addItemWithTitle:@"Running in Background" action:nil keyEquivalent:@""];
    head.enabled = NO;
    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* open = [menu addItemWithTitle:@"Open ImCode" action:@selector(openWindow:) keyEquivalent:@""];
    open.target = self;
    NSMenuItem* stop = [menu addItemWithTitle:@"Stop Running in Background" action:@selector(stopCore:) keyEquivalent:@""];
    stop.target = self;
    return menu;
}
- (void)openWindow:(id)sender {
    CoreServer::launchWindow(gDir);
}
- (BOOL)applicationShouldHandleReopen:(NSApplication*)app hasVisibleWindows:(BOOL)visible {
    CoreServer::launchWindow(gDir); // a click on the tile opens the window
    return NO;
}
- (void)stopCore:(id)sender {
    const int working = CoreServer::working();
    if (working == 0) {
        CoreServer::requestStop();
        return;
    }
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
    int run(const std::filesystem::path& dir) {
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
            // the tile shows while no window is attached
            [NSTimer scheduledTimerWithTimeInterval:0.5 repeats:YES block:^(NSTimer*) {
                const NSApplicationActivationPolicy want = CoreServer::clients() > 0 ? NSApplicationActivationPolicyAccessory : NSApplicationActivationPolicyRegular;
                if (NSApp.activationPolicy != want) {
                    [NSApp setActivationPolicy:want];
                }
            }];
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
