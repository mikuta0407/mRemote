#import "mr_mac_window_close.h"
#import <objc/message.h>
#import <objc/runtime.h>

/* UIKit offers no way to stop a Mac window from closing: a scene is simply
 * destroyed. AppKit's NSWindow -performClose: is what the close button and
 * File > Close send, so it is replaced here, by name, as Catalyst cannot import
 * AppKit. Catalyst's NSWindow lists the UIWindows it hosts: -uiWindows from
 * macOS 27, -_uiWindows before. Without either the handler gets no windows and
 * falls back to the key window, which is what ⌘W and File > Close close. */

static MRMacWindowCloseHandler mr_close_handler;
static IMP mr_original_perform_close;

static SEL mr_hosted_windows_selector(id window) {
    for (NSString *name in @[ @"uiWindows", @"_uiWindows" ]) {
        SEL selector = NSSelectorFromString(name);
        if ([window respondsToSelector:selector]) {
            return selector;
        }
    }
    return NULL;
}

static void mr_perform_close(id self, SEL _cmd, id sender) {
    /* Only UIKit's windows: an AppKit panel of its own closes as it is. */
    if (mr_close_handler != nil && [NSStringFromClass([self class]) hasPrefix:@"UINS"]) {
        SEL hosted = mr_hosted_windows_selector(self);
        id value = hosted != NULL ? ((id (*)(id, SEL))objc_msgSend)(self, hosted) : nil;
        NSMutableArray<UIWindow *> *windows = [NSMutableArray array];
        if ([value conformsToProtocol:@protocol(NSFastEnumeration)]) {
            for (id window in (id<NSFastEnumeration>)value) {
                if ([window isKindOfClass:[UIWindow class]]) {
                    [windows addObject:window];
                }
            }
        }
        if (!mr_close_handler(windows)) {
            return;
        }
    }
    ((void (*)(id, SEL, id))mr_original_perform_close)(self, _cmd, sender);
}

void mr_mac_window_close_guard_install(MRMacWindowCloseHandler handler) {
#if TARGET_OS_MACCATALYST
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class windowClass = NSClassFromString(@"NSWindow");
        SEL selector = NSSelectorFromString(@"performClose:");
        Method method = windowClass != Nil ? class_getInstanceMethod(windowClass, selector) : NULL;
        if (method == NULL) {
            return;
        }
        mr_close_handler = [handler copy];
        mr_original_perform_close = method_setImplementation(method, (IMP)mr_perform_close);
    });
#else
    (void)handler;
#endif
}
