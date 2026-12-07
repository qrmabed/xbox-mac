/*
 * The Mac menu bar of the korys kool konsoles family (common/DESIGN.md,
 * "Menus"): the same menus, names and keys in every app. Replaces SDL's
 * default menus. Items that change the machine are queued for xemu's own
 * UI loop (korys_menu_post, ui/xui/home.cc); the Mac's own items (Hide,
 * Minimize, Quit, Show Saves in Finder) are done here.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#import <AppKit/AppKit.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <objc/message.h>
#include "xemu-korys.h"

@interface KorysMenu : NSObject <NSMenuDelegate>
@end

@implementation KorysMenu

- (void)post:(NSMenuItem *)item
{
    korys_menu_post((int)item.tag);
}

- (void)about:(id)sender
{
    NSString *app = @(korys_app_name());
    [NSApp orderFrontStandardAboutPanelWithOptions:@{
        NSAboutPanelOptionApplicationName : app
    }];
}

- (void)showSaves:(id)sender
{
    const char *dir = korys_settings_dir();
    if (dir && dir[0]) {
        [[NSWorkspace sharedWorkspace]
            openURL:[NSURL fileURLWithPath:@(dir) isDirectory:YES]];
    }
}

- (void)minimize:(id)sender
{
    NSWindow *w = [NSApp keyWindow] ?: [NSApp mainWindow];
    if (!w) {
        w = [[NSApp windows] firstObject];
    }
    [w miniaturize:sender];
}

- (BOOL)validateMenuItem:(NSMenuItem *)item
{
    bool playing = korys_menu_playing();
    switch (item.tag) {
    case KORYS_MENU_PAUSE:
        item.title = korys_menu_paused() && playing ? @"Resume" : @"Pause";
        return playing;
    case KORYS_MENU_RESTART:
    case KORYS_MENU_SAVE_STATE:
    case KORYS_MENU_HOME:
        return playing;
    case KORYS_MENU_LOAD_STATE:
        return playing && korys_menu_has_state();
    case KORYS_MENU_RUMBLE:
        item.state = korys_menu_rumble() ? NSControlStateValueOn :
                                           NSControlStateValueOff;
        return YES;
    default:
        return YES;
    }
}

static NSMenuItem *Add(NSMenu *menu, NSString *title, SEL action, id target,
                       NSString *key, NSEventModifierFlags mods, int tag)
{
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title
                                                  action:action
                                           keyEquivalent:key ?: @""];
    item.keyEquivalentModifierMask = mods;
    item.target = target;
    item.tag = tag;
    [menu addItem:item];
    return item;
}

/* Controls: filled each time it opens, so it shows who is plugged in now */
- (void)menuNeedsUpdate:(NSMenu *)menu
{
    [menu removeAllItems];
    char *players = korys_menu_players();
    NSString *text = @(players ? players : "");
    free(players);
    bool any = false;
    for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
        if (line.length) {
            Add(menu, line, NULL, nil, nil, 0, 0);
            any = true;
        }
    }
    if (!any) {
        Add(menu, @"No controller: plug one in to play", NULL, nil, nil, 0, 0);
    }
    [menu addItem:[NSMenuItem separatorItem]];
    Add(menu, @"Rumble", @selector(post:), self, nil, 0, KORYS_MENU_RUMBLE);
    [menu addItem:[NSMenuItem separatorItem]];
    Add(menu, @"Controller Settings…", @selector(post:), self, nil, 0,
        KORYS_MENU_CONTROLLER_SETTINGS);
}

@end

void xemu_mac_hide_bars(void)
{
    [[NSApplication sharedApplication]
        setPresentationOptions:NSApplicationPresentationAutoHideDock |
                               NSApplicationPresentationAutoHideMenuBar];
}

int xemu_mac_top_strip(void)
{
    NSScreen *screen = [[NSScreen screens] firstObject];
    if (screen && [screen respondsToSelector:@selector(safeAreaInsets)]) {
        CGFloat top = screen.safeAreaInsets.top;
        if (top > 0.5 && top < 100) {
            return (int)(top + 0.5);
        }
    }
    return 0;
}


// ---- leaving a game with the controller
// The two small middle buttons held together (View + Menu on an Xbox pad, Create + Options on a PlayStation one,
// - and + on a Switch one) for a second put the game away, like "Back to Home" in the Game menu. Read straight from
// the Mac's own controller list, by name, so nothing has to be linked and the emulator's own controller code is
// left alone.
static BOOL KorysComboHeld(void) {
    static Class gc;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dlopen("/System/Library/Frameworks/GameController.framework/GameController", RTLD_LAZY);
        gc = NSClassFromString(@"GCController");
    });
    if (!gc)
        return NO;
    @try {
        NSArray *pads = ((id (*)(id, SEL))objc_msgSend)((id)gc, sel_registerName("controllers"));
        for (id pad in pads) {
            id ext = [pad valueForKey:@"extendedGamepad"];
            if (!ext || ext == [NSNull null])
                continue;
            id menu = [ext valueForKey:@"buttonMenu"];
            id options = [ext valueForKey:@"buttonOptions"];
            if (menu && options && menu != [NSNull null] && options != [NSNull null] &&
                [[menu valueForKey:@"pressed"] boolValue] && [[options valueForKey:@"pressed"] boolValue])
                return YES;
        }
    } @catch (NSException *e) {
    }
    return NO;
}

bool xemu_mac_combo_held(void)
{
    return KorysComboHeld();
}

static KorysMenu *s_target;

void xemu_mac_menu_install(void)
{
    if (s_target) {
        return;
    }
    s_target = [[KorysMenu alloc] init];
    KorysMenu *t = s_target;
    NSString *app = @(korys_app_name());
    const NSEventModifierFlags cmd = NSEventModifierFlagCommand;

    /* No "Enter Full Screen" added by AppKit on its own: ours is in Window */
    [[NSUserDefaults standardUserDefaults]
        setBool:NO
         forKey:@"NSFullScreenMenuItemEverywhere"];

    NSMenu *bar = [[NSMenu alloc] initWithTitle:@""];

    /* ‹App› */
    NSMenu *m = [[NSMenu alloc] initWithTitle:app];
    Add(m, [@"About " stringByAppendingString:app], @selector(about:), t, nil,
        0, 0);
    [m addItem:[NSMenuItem separatorItem]];
    Add(m, @"Settings…", @selector(post:), t, @",", cmd,
        KORYS_MENU_SETTINGS);
    [m addItem:[NSMenuItem separatorItem]];
    Add(m, [@"Hide " stringByAppendingString:app], @selector(hide:), NSApp,
        @"h", cmd, 0);
    Add(m, @"Hide Others", @selector(hideOtherApplications:), NSApp, @"h",
        cmd | NSEventModifierFlagOption, 0);
    Add(m, @"Show All", @selector(unhideAllApplications:), NSApp, nil, 0, 0);
    [m addItem:[NSMenuItem separatorItem]];
    /* SDL turns terminate: into its quit event: xemu quits at once */
    Add(m, [@"Quit " stringByAppendingString:app], @selector(terminate:),
        NSApp, @"q", cmd, 0);
    [bar addItemWithTitle:app action:NULL keyEquivalent:@""].submenu = m;

    /* File */
    m = [[NSMenu alloc] initWithTitle:@"File"];
    Add(m, @"Open Game…", @selector(post:), t, @"o", cmd,
        KORYS_MENU_OPEN_GAME);
    Add(m, @"Show Saves in Finder", @selector(showSaves:), t, nil, 0, 0);
    [bar addItemWithTitle:@"File" action:NULL keyEquivalent:@""].submenu = m;

    /* Game: works only while a game runs (validateMenuItem) */
    m = [[NSMenu alloc] initWithTitle:@"Game"];
    Add(m, @"Pause", @selector(post:), t, @"p", cmd, KORYS_MENU_PAUSE);
    Add(m, @"Restart", @selector(post:), t, @"r", cmd, KORYS_MENU_RESTART);
    [m addItem:[NSMenuItem separatorItem]];
    Add(m, @"Save State", @selector(post:), t, @"s", cmd,
        KORYS_MENU_SAVE_STATE);
    Add(m, @"Load State", @selector(post:), t, @"l", cmd,
        KORYS_MENU_LOAD_STATE);
    [m addItem:[NSMenuItem separatorItem]];
    Add(m, @"Back to Home", @selector(post:), t, @".", cmd, KORYS_MENU_HOME);
    [bar addItemWithTitle:@"Game" action:NULL keyEquivalent:@""].submenu = m;

    /* Controls: filled when opened (menuNeedsUpdate) */
    m = [[NSMenu alloc] initWithTitle:@"Controls"];
    m.delegate = t;
    [t menuNeedsUpdate:m];
    [bar addItemWithTitle:@"Controls" action:NULL keyEquivalent:@""].submenu =
        m;

    /* Window */
    m = [[NSMenu alloc] initWithTitle:@"Window"];
    Add(m, @"Minimize", @selector(minimize:), t, @"m", cmd, 0);
    Add(m, @"Enter Full Screen", @selector(post:), t, @"f",
        cmd | NSEventModifierFlagControl, KORYS_MENU_FULL_SCREEN);
    [bar addItemWithTitle:@"Window" action:NULL keyEquivalent:@""].submenu = m;

    [NSApp setMainMenu:bar];
}
