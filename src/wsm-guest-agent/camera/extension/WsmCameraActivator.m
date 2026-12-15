// WsmCameraActivator.m - the tiny app that carries the WSM Camera extension and asks macOS to activate (or deactivate) it.
//   "/Applications/WSM Camera.app/Contents/MacOS/WSM Camera" [--deactivate]
// macOS only activates system extensions from apps in /Applications, and only under the conditions in
// WsmCameraExtension.m (Developer ID + notarization, or developer mode with SIP off). The result is printed and logged.
#import <Foundation/Foundation.h>
#import <SystemExtensions/SystemExtensions.h>

static NSString *const kExtensionID = @"com.wsm.camera.extension";

@interface Delegate : NSObject <OSSystemExtensionRequestDelegate>
@end

@implementation Delegate
- (OSSystemExtensionReplacementAction)request:(OSSystemExtensionRequest *)request
                  actionForReplacingExtension:(OSSystemExtensionProperties *)existing
                                withExtension:(OSSystemExtensionProperties *)ext
{
    return OSSystemExtensionReplacementActionReplace;   // a rebuilt extension replaces the old one
}
- (void)requestNeedsUserApproval:(OSSystemExtensionRequest *)request
{
    printf("WSM Camera: approve the extension in System Settings > General > Login Items & Extensions > Camera Extensions\n");
}
- (void)request:(OSSystemExtensionRequest *)request didFinishWithResult:(OSSystemExtensionRequestResult)result
{
    printf("WSM Camera: done (%s)\n", result == OSSystemExtensionRequestCompleted ? "active" : "active after reboot");
    exit(0);
}
- (void)request:(OSSystemExtensionRequest *)request didFailWithError:(NSError *)error
{
    // Typical without Developer ID: OSSystemExtensionErrorCodeSignatureInvalid / ...RequestCanceled / 4 (extension not found
    // because the app is not in /Applications) - see docs/virtual-devices.md, "Camera".
    printf("WSM Camera: failed: %s (code %ld)\n", error.localizedDescription.UTF8String, (long)error.code);
    exit(1);
}
@end

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        BOOL off = argc > 1 && strcmp(argv[1], "--deactivate") == 0;
        Delegate *d = [Delegate new];
        dispatch_queue_t q = dispatch_get_main_queue();
        OSSystemExtensionRequest *r = off ? [OSSystemExtensionRequest deactivationRequestForExtension:kExtensionID queue:q]
                                          : [OSSystemExtensionRequest activationRequestForExtension:kExtensionID queue:q];
        r.delegate = d;
        [[OSSystemExtensionManager sharedManager] submitRequest:r];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_SEC), q, ^{
            printf("WSM Camera: no answer from sysextd after 2 minutes\n");
            exit(2);
        });
        dispatch_main();
    }
}
