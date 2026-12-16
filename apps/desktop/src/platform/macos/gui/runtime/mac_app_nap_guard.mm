#import <Foundation/Foundation.h>

#include "mac_app_nap_guard.h"

namespace crossdesk {

void* BeginMacLatencyCriticalActivity(const char* reason) {
  @autoreleasepool {
    NSString* ns_reason =
        (reason && reason[0] != '\0')
            ? [NSString stringWithUTF8String:reason]
            : @"CrossDesk is sharing the desktop";
    const NSActivityOptions options =
        NSActivityUserInitiated | NSActivityLatencyCritical;
    id<NSObject> token =
        [[NSProcessInfo processInfo] beginActivityWithOptions:options
                                                       reason:ns_reason];
    if (!token) return nullptr;
    return (__bridge_retained void*)token;
  }
}

void EndMacLatencyCriticalActivity(void* token) {
  if (!token) return;
  @autoreleasepool {
    id<NSObject> activity = (__bridge_transfer id<NSObject>)token;
    [[NSProcessInfo processInfo] endActivity:activity];
  }
}

}  // namespace crossdesk
