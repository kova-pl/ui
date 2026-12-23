#if defined(__APPLE__)
#import <AppKit/AppKit.h>
#include "kova/ffi/kova_ui_os_caps.h"

static KovaOsCapStatus open_url(const KovaOsPacket *in, KovaOsPacket *) {
    @autoreleasepool {
        @try {
            if (!in || !in->data || !in->len) return KOVA_OS_CAP_INVALID_ARG;
            NSString *text = [[NSString alloc] initWithBytes:in->data length:in->len
                                                   encoding:NSUTF8StringEncoding];
            NSURL *url = text ? [NSURL URLWithString:text] : nil;
#if !__has_feature(objc_arc)
            [text release];
#endif
            if (!url.host.length || ![@[@"http", @"https"] containsObject:url.scheme.lowercaseString])
                return KOVA_OS_CAP_INVALID_ARG;
            return [[NSWorkspace sharedWorkspace] openURL:url] ? KOVA_OS_CAP_OK : KOVA_OS_CAP_DENIED;
        } @catch (NSException *) {
            return KOVA_OS_CAP_DENIED;
        }
    }
}

extern "C" void kova_os_caps_install_platform(const KovaOsCapsVTable *);

extern "C" void kova_os_caps_init_macos(void) {
    static const KovaOsCapsVTable host = [] {
        auto table = *kova_os_caps_default();
        table.open_external_url = open_url;
        return table;
    }();
    kova_os_caps_install_platform(&host);
}
#endif
