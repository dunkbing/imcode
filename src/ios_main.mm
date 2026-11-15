// ios: uikit owns the loop; the root controller creates the shell (imcodeCreateShell, main.cpp)
#import "imshell/ios.h"

bool imcodeCreateShell();

@interface ImCodeViewController : ImShellViewController
@end

@implementation ImCodeViewController
- (void)loadView {
    [super loadView];
    if (!imcodeCreateShell()) {
        NSLog(@"imcode: the shell failed to start");
    }
}
@end

int main(int argc, char* argv[]) {
    @autoreleasepool {
        // ~ is read-only on a device: the data goes to the container's Library
        setenv("HOME", [NSHomeDirectory() stringByAppendingPathComponent:@"Library"].UTF8String, 1);
        return imshell::RunUIKit(argc, argv, ImCodeViewController.class);
    }
}
