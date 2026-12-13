#include <stdlib.h>
#import <AppKit/AppKit.h>
#include "setup_eula.h"

bool setup_eula_present(const char *title, const char *text) {
    if (getenv("SWITCHOS_AUTOPILOT")) return true;
    if (!NSThread.isMainThread || !NSApp) return false;
    @autoreleasepool {
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = [NSString stringWithUTF8String:title];
        [alert addButtonWithTitle:@"Close"];
        NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0,0,540,300)];
        scroll.hasVerticalScroller = YES;
        scroll.borderType = NSBezelBorder;
        NSSize size = scroll.contentSize;
        NSTextView *view = [[NSTextView alloc] initWithFrame:NSMakeRect(0,0,size.width,size.height)];
        view.editable = NO;
        view.selectable = YES;
        view.verticallyResizable = YES;
        view.horizontallyResizable = NO;
        view.autoresizingMask = NSViewWidthSizable;
        view.textContainer.widthTracksTextView = YES;
        view.textContainerInset = NSMakeSize(12,10);
        view.font = [NSFont systemFontOfSize:NSFont.systemFontSize];
        view.string = [NSString stringWithUTF8String:text];
        scroll.documentView = view;
        alert.accessoryView = scroll;
        [view scrollRangeToVisible:NSMakeRange(0,0)];
        [alert runModal];
        return true;
    }
}
