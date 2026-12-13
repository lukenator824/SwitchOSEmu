#include <stdlib.h>
#import <AppKit/AppKit.h>
#include "setup_profile.h"

bool setup_profile_create(SetupProfiles *profiles, u8 uid_out[16]) {
    if (getenv("SWITCHOS_AUTOPILOT") && profiles->count < SETUP_MAX_PROFILES)
        return setup_profile_add(profiles, "Player", 0, setup_icons[0].jpeg, setup_icons[0].size, uid_out);
    if (profiles->count >= SETUP_MAX_PROFILES || !NSThread.isMainThread) return false;
    @autoreleasepool {
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = @"Create a local user";
        alert.informativeText = @"Choose a nickname and an icon.";
        [alert addButtonWithTitle:@"Create"];
        [alert addButtonWithTitle:@"Back"].keyEquivalent = @"\033";

        NSView *fields = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 310, 70)];
        NSTextField *nickname = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 44, 310, 24)];
        nickname.placeholderString = @"Nickname";
        nickname.accessibilityLabel = @"Nickname";
        NSPopUpButton *icons = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(0, 0, 310, 38) pullsDown:NO];
        icons.accessibilityLabel = @"User icon";
        for (unsigned i = 0; i < 3; i++) {
            const SetupProfileIcon *icon = &setup_icons[i];
            NSData *data = [NSData dataWithBytes:icon->jpeg length:icon->size];
            NSImage *thumbnail = [[NSImage alloc] initWithData:data];
            thumbnail.size = NSMakeSize(24,24);
            [icons addItemWithTitle:[NSString stringWithUTF8String:icon->name]];
            icons.lastItem.image = thumbnail;
        }
        [fields addSubview:nickname];
        [fields addSubview:icons];
        alert.accessoryView = fields;
        alert.window.initialFirstResponder = nickname;
        while ([alert runModal] == NSAlertFirstButtonReturn) {
            NSString *name = [nickname.stringValue stringByTrimmingCharactersInSet:
                              NSCharacterSet.whitespaceAndNewlineCharacterSet];
            __block NSUInteger characters = 0;
            [name enumerateSubstringsInRange:NSMakeRange(0, name.length)
                                     options:NSStringEnumerationByComposedCharacterSequences
                                  usingBlock:^(NSString *part, NSRange range, NSRange enclosing, BOOL *stop) {
                (void)part; (void)range; (void)enclosing; (void)stop; characters++;
            }];
            if (characters < 1 || characters > 10 || [name lengthOfBytesUsingEncoding:NSUTF8StringEncoding] > 31) {
                alert.informativeText = @"Use 1–10 characters and at most 31 UTF-8 bytes for the nickname.";
                continue;
            }
            NSUInteger choice = icons.indexOfSelectedItem;
            const SetupProfileIcon *icon = &setup_icons[choice];
            return setup_profile_add(profiles, name.UTF8String, (unsigned)choice, icon->jpeg, icon->size, uid_out);
        }
        return false;
    }
}
