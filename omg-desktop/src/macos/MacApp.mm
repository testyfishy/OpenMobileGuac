#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#import "macos/MetalView.h"

#include "core/ConfigStore.h"
#include "core/Keysyms.h"
#include "core/Utf8.h"
#include "net/GuacApi.h"
#include "net/GuacSession.h"
#include "net/HttpClient.h"
#include "net/RfbClient.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

NSString* toNS(const std::string& s)
{
    return [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding] ?: @"";
}

std::string fromNS(NSString* s)
{
    return (s && s.UTF8String) ? std::string(s.UTF8String) : std::string();
}

std::string generateId()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    char buf[48];
    std::snprintf(buf, sizeof(buf), "srv-%llx", static_cast<unsigned long long>(now));
    return buf;
}

NSColor* omgColor(double r, double g, double b, double a = 1.0)
{
    return [NSColor colorWithSRGBRed:r / 255.0 green:g / 255.0 blue:b / 255.0 alpha:a];
}

// Exact OpenMobileGuac flagship dark palette
NSColor* kBgWindow() { return omgColor(18, 21, 27); }      // #12151B
NSColor* kBgCard() { return omgColor(26, 31, 40); }        // #1A1F28
NSColor* kBgSurface2() { return omgColor(37, 44, 56); }    // #252C38
NSColor* kBorderColor() { return omgColor(52, 61, 77); }   // #343D4D
NSColor* kAccentColor() { return omgColor(92, 200, 168); } // #5CC8A8
NSColor* kAccentSoft() { return omgColor(20, 54, 48); }    // #143630
NSColor* kSkySoft() { return omgColor(18, 48, 68); }       // #123044
NSColor* kSkyText() { return omgColor(100, 200, 255); }    // #64C8FF
NSColor* kAmberSoft() { return omgColor(62, 44, 18); }     // #3E2C12
NSColor* kAmberText() { return omgColor(251, 191, 36); }   // #FBBF24
NSColor* kDangerText() { return omgColor(248, 113, 113); } // #F87171
NSColor* kTextPrimary() { return omgColor(240, 243, 248); }// #F0F3F8
NSColor* kTextMuted() { return omgColor(168, 178, 196); }  // #A8B2C4

NSView* makeCardView()
{
    NSView* v = [[NSView alloc] initWithFrame:NSZeroRect];
    v.translatesAutoresizingMaskIntoConstraints = NO;
    v.wantsLayer = YES;
    v.layer.backgroundColor = kBgCard().CGColor;
    v.layer.borderColor = kBorderColor().CGColor;
    v.layer.borderWidth = 1.0;
    v.layer.cornerRadius = 10.0;
    return v;
}

} // namespace

@interface OmgAppDelegate : NSObject <NSApplicationDelegate, NSTableViewDataSource, NSTableViewDelegate, NSWindowDelegate, NSTextFieldDelegate>
@end

@implementation OmgAppDelegate {
    NSWindow* _window;
    NSView* _launcherView;
    NSView* _sessionView;
    OmgMetalView* _metalView;

    // Launcher controls (100% Auto Layout — never clips on 13"/14" MacBooks!)
    NSTableView* _profileTable;
    NSTextField* _lblProfilesEmpty;
    NSSegmentedControl* _kindSegment;
    NSTextField* _lblAddr;
    NSTextField* _lblUser;
    NSTextField* _lblPass;
    NSTextField* _editName;
    NSTextField* _editAddr;
    NSTextField* _editUser;
    NSSecureTextField* _editPass;
    NSButton* _chkRemember;
    NSButton* _btnConnect;
    NSButton* _btnDelete;
    NSTextField* _lblConnsHeader;
    NSTextField* _editFilter;
    NSScrollView* _connScroll;
    NSTableView* _connTable;
    NSTextField* _lblConnsEmpty;
    NSButton* _btnOpenConn;
    NSTextField* _lblStatus;

    // Session toolbar
    NSButton* _btnSpeed;
    NSButton* _btnCas;
    NSButton* _btnSwapCmd;
    NSButton* _btnScale;
    NSTextField* _lblStats;

    omg::ConfigStore _config;
    omg::HttpClient _http;
    std::string _selectedProfileId;
    omg::ProfileKind _editingKind;
    omg::GuacAuthSession _activeAuth;
    std::vector<omg::GuacConnectionItem> _allConns;
    std::vector<omg::GuacConnectionItem> _filteredConns;

    std::unique_ptr<omg::IRemoteSession> _session;
    omg::ProfileKind _lastSessionKind;
    omg::GuacConnectionItem _lastGuacConn;
    omg::ServerProfile _lastVncProfile;

    std::thread _authThread;
    std::atomic<bool> _shuttingDown;
    std::mutex _tlsMu;
    std::condition_variable _tlsCv;
    bool _tlsDone;
    bool _tlsAccepted;

    NSTimer* _uiTimer;
    NSInteger _lastPasteboardCount;
    std::string _lastRemoteClip;
}

- (void)setupMainMenu
{
    // Essential macOS Application + Edit + Window menu so Cmd+V, Cmd+C, Cmd+A, Cmd+Z, Cmd+Q, Cmd+W work!
    NSMenu* mainMenu = [[NSMenu alloc] init];

    NSMenuItem* appItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:appItem];
    NSMenu* appMenu = [[NSMenu alloc] initWithTitle:@"OpenMobileGuac Desktop"];
    [appMenu addItemWithTitle:@"Quit OpenMobileGuac Desktop" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;

    NSMenuItem* editItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:editItem];
    NSMenu* editMenu = [[NSMenu alloc] initWithTitle:@"Edit"];
    [editMenu addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [editMenu addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"Z"];
    [editMenu addItem:[NSMenuItem separatorItem]];
    [editMenu addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [editMenu addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [editMenu addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [editMenu addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    editItem.submenu = editMenu;

    NSMenuItem* winItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:winItem];
    NSMenu* winMenu = [[NSMenu alloc] initWithTitle:@"Window"];
    [winMenu addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [winMenu addItemWithTitle:@"Toggle Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"];
    [winMenu addItemWithTitle:@"Close Window" action:@selector(performClose:) keyEquivalent:@"w"];
    winItem.submenu = winMenu;

    NSApp.mainMenu = mainMenu;
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification
{
    (void)notification;
    _shuttingDown.store(false);
    [self setupMainMenu];

    _config.load(omg::ConfigStore::defaultPortablePath());
    _http.setConfigStore(&_config);

    __weak OmgAppDelegate* weakSelf = self;
    _http.setTlsTrustPrompt([weakSelf](const std::string& hostKey, const std::string& fp, bool isMismatch) -> bool {
        __strong OmgAppDelegate* strongSelf = weakSelf;
        if (!strongSelf || strongSelf->_shuttingDown.load()) return false;

        std::unique_lock<std::mutex> lock(strongSelf->_tlsMu);
        strongSelf->_tlsDone = false;
        strongSelf->_tlsAccepted = false;

        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* s = weakSelf;
            if (!s) return;
            bool ok = false;
            if (!s->_shuttingDown.load()) {
                NSAlert* alert = [[NSAlert alloc] init];
                alert.messageText = isMismatch ? @"TLS Certificate Mismatch!" : @"Trust Server Certificate?";
                alert.informativeText = [NSString stringWithFormat:@"%s\n\nSHA-256:\n%s\n\nTrust and pin this certificate in omg-desktop.json?",
                    hostKey.c_str(), fp.c_str()];
                [alert addButtonWithTitle:@"Trust & Pin"];
                [alert addButtonWithTitle:@"Cancel"];
                ok = ([alert runModal] == NSAlertFirstButtonReturn);
            }
            {
                std::lock_guard<std::mutex> lk(s->_tlsMu);
                s->_tlsAccepted = ok;
                s->_tlsDone = true;
            }
            s->_tlsCv.notify_all();
        });

        strongSelf->_tlsCv.wait(lock, [&] {
            return strongSelf->_tlsDone || strongSelf->_shuttingDown.load();
        });
        return strongSelf->_tlsAccepted && !strongSelf->_shuttingDown.load();
    });

    // Clamp initial window size cleanly inside the visible screen (13"/14" MacBook safe!)
    NSScreen* screen = [NSScreen mainScreen];
    const NSRect vis = screen ? screen.visibleFrame : NSMakeRect(0, 0, 1440, 900);
    const CGFloat initW = std::min<CGFloat>(_config.prefs().windowWidth, vis.size.width - 40);
    const CGFloat initH = std::min<CGFloat>(_config.prefs().windowHeight, vis.size.height - 40);

    _window = [[NSWindow alloc]
        initWithContentRect:NSMakeRect(0, 0, std::max<CGFloat>(880, initW), std::max<CGFloat>(580, initH))
                  styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                             | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
                    backing:NSBackingStoreBuffered
                      defer:NO];
    _window.title = @"OpenMobileGuac Desktop";
    _window.minSize = NSMakeSize(880, 580);
    _window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    _window.backgroundColor = kBgWindow();
    _window.delegate = self;
    [_window center];

    [self buildLauncherUi];
    [self buildSessionUi];

    _window.contentView = _launcherView;
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];

    if (!_config.profiles().empty()) {
        _selectedProfileId = _config.profiles()[0].id;
        [_profileTable reloadData];
        [_profileTable selectRowIndexes:[NSIndexSet indexSetWithIndex:0] byExtendingSelection:NO];
        [self loadProfileIntoEditor:&_config.profiles()[0]];
    } else {
        [self loadProfileIntoEditor:nullptr];
    }
    [self updateEmptyStates];

    _lastPasteboardCount = [NSPasteboard generalPasteboard].changeCount;
    _uiTimer = [NSTimer scheduledTimerWithTimeInterval:0.4 target:self selector:@selector(onTick:) userInfo:nil repeats:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender
{
    (void)sender;
    return YES;
}

- (void)windowDidResignKey:(NSNotification*)notification
{
    (void)notification;
    if (_metalView) [_metalView releaseAllInputs];
}

- (void)applicationWillTerminate:(NSNotification*)notification
{
    (void)notification;
    _shuttingDown.store(true);
    {
        std::lock_guard<std::mutex> lk(_tlsMu);
        _tlsDone = true;
        _tlsAccepted = false;
    }
    _tlsCv.notify_all();

    [_uiTimer invalidate];
    if (_session) {
        _session->disconnect();
        _session.reset();
    }
    if (_authThread.joinable()) {
        _authThread.join();
    }
    _config.prefs().windowWidth = static_cast<int>(_window.frame.size.width);
    _config.prefs().windowHeight = static_cast<int>(_window.frame.size.height);
    _config.save(_config.activePath());
}

- (NSTextField*)makeLabel:(NSString*)text size:(CGFloat)sz bold:(BOOL)bold muted:(BOOL)muted
{
    NSTextField* lbl = [NSTextField labelWithString:text];
    lbl.translatesAutoresizingMaskIntoConstraints = NO;
    lbl.textColor = muted ? kTextMuted() : kTextPrimary();
    lbl.font = bold ? [NSFont boldSystemFontOfSize:sz] : [NSFont systemFontOfSize:sz];
    return lbl;
}

- (NSButton*)makeButton:(NSString*)title action:(SEL)sel primary:(BOOL)primary
{
    NSButton* b = [NSButton buttonWithTitle:title target:self action:sel];
    b.translatesAutoresizingMaskIntoConstraints = NO;
    b.bezelStyle = NSBezelStyleRounded;
    if (primary) {
        b.bezelColor = kAccentColor();
        b.keyEquivalent = @"\r";
    }
    return b;
}

- (void)buildLauncherUi
{
    _launcherView = [[NSView alloc] initWithFrame:_window.contentView.bounds];
    _launcherView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    NSView* sidebarCard = makeCardView();
    NSView* editorCard = makeCardView();
    NSView* connsCard = makeCardView();

    _lblStatus = [self makeLabel:@"Ready — enter your Guacamole server or Direct VNC host and press Return." size:12 bold:NO muted:YES];

    [_launcherView addSubview:sidebarCard];
    [_launcherView addSubview:editorCard];
    [_launcherView addSubview:connsCard];
    [_launcherView addSubview:_lblStatus];

    // ---- Sidebar Card ----
    NSTextField* brand = [self makeLabel:@"OpenMobileGuac" size:16 bold:YES muted:NO];
    NSTextField* brandSub = [self makeLabel:[NSString stringWithFormat:@"Desktop v%s · Portable", OMG_DESKTOP_VERSION] size:11 bold:NO muted:YES];

    NSScrollView* pScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    pScroll.translatesAutoresizingMaskIntoConstraints = NO;
    pScroll.hasVerticalScroller = YES;
    pScroll.drawsBackground = NO;
    pScroll.borderType = NSNoBorder;

    _profileTable = [[NSTableView alloc] initWithFrame:NSZeroRect];
    _profileTable.backgroundColor = [NSColor clearColor];
    _profileTable.headerView = nil;
    _profileTable.rowHeight = 52;
    _profileTable.intercellSpacing = NSMakeSize(0, 6);
    NSTableColumn* pCol = [[NSTableColumn alloc] initWithIdentifier:@"profile"];
    pCol.resizingMask = NSTableColumnAutoresizingMask;
    [_profileTable addTableColumn:pCol];
    _profileTable.dataSource = self;
    _profileTable.delegate = self;
    _profileTable.doubleAction = @selector(onSignInOrConnect:);
    _profileTable.target = self;
    pScroll.documentView = _profileTable;

    _lblProfilesEmpty = [self makeLabel:@"No saved servers yet.\nClick + Guac or + VNC below." size:12 bold:NO muted:YES];
    _lblProfilesEmpty.alignment = NSTextAlignmentCenter;

    NSButton* btnAddG = [self makeButton:@"+ Guac" action:@selector(onNewGuac:) primary:NO];
    NSButton* btnAddV = [self makeButton:@"+ VNC" action:@selector(onNewVnc:) primary:NO];
    _btnDelete = [self makeButton:@"Delete" action:@selector(onDeleteProfile:) primary:NO];

    NSStackView* sideBtns = [NSStackView stackViewWithViews:@[btnAddG, btnAddV, _btnDelete]];
    sideBtns.translatesAutoresizingMaskIntoConstraints = NO;
    sideBtns.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    sideBtns.distribution = NSStackViewDistributionFillEqually;
    sideBtns.spacing = 6;

    [sidebarCard addSubview:brand];
    [sidebarCard addSubview:brandSub];
    [sidebarCard addSubview:pScroll];
    [sidebarCard addSubview:_lblProfilesEmpty];
    [sidebarCard addSubview:sideBtns];

    [NSLayoutConstraint activateConstraints:@[
        [brand.topAnchor constraintEqualToAnchor:sidebarCard.topAnchor constant:16],
        [brand.leadingAnchor constraintEqualToAnchor:sidebarCard.leadingAnchor constant:16],
        [brand.trailingAnchor constraintEqualToAnchor:sidebarCard.trailingAnchor constant:-16],

        [brandSub.topAnchor constraintEqualToAnchor:brand.bottomAnchor constant:2],
        [brandSub.leadingAnchor constraintEqualToAnchor:brand.leadingAnchor],
        [brandSub.trailingAnchor constraintEqualToAnchor:brand.trailingAnchor],

        [pScroll.topAnchor constraintEqualToAnchor:brandSub.bottomAnchor constant:12],
        [pScroll.leadingAnchor constraintEqualToAnchor:sidebarCard.leadingAnchor constant:12],
        [pScroll.trailingAnchor constraintEqualToAnchor:sidebarCard.trailingAnchor constant:-12],
        [pScroll.bottomAnchor constraintEqualToAnchor:sideBtns.topAnchor constant:-12],

        [_lblProfilesEmpty.centerXAnchor constraintEqualToAnchor:pScroll.centerXAnchor],
        [_lblProfilesEmpty.centerYAnchor constraintEqualToAnchor:pScroll.centerYAnchor],
        [_lblProfilesEmpty.widthAnchor constraintLessThanOrEqualToAnchor:pScroll.widthAnchor constant:-16],

        [sideBtns.leadingAnchor constraintEqualToAnchor:sidebarCard.leadingAnchor constant:12],
        [sideBtns.trailingAnchor constraintEqualToAnchor:sidebarCard.trailingAnchor constant:-12],
        [sideBtns.bottomAnchor constraintEqualToAnchor:sidebarCard.bottomAnchor constant:-14],
    ]];

    // ---- Editor Card ----
    NSTextField* editHdr = [self makeLabel:@"Server Connection" size:13 bold:YES muted:NO];
    _kindSegment = [NSSegmentedControl segmentedControlWithLabels:@[@"Apache Guacamole", @"Direct VNC"]
                                                     trackingMode:NSSegmentSwitchTrackingSelectOne
                                                           target:self
                                                           action:@selector(onKindSegmentChanged:)];
    _kindSegment.translatesAutoresizingMaskIntoConstraints = NO;
    _kindSegment.selectedSegment = 0;

    NSTextField* lName = [self makeLabel:@"LABEL" size:10 bold:YES muted:YES];
    _lblAddr = [self makeLabel:@"SERVER URL" size:10 bold:YES muted:YES];
    _lblUser = [self makeLabel:@"USERNAME" size:10 bold:YES muted:YES];
    _lblPass = [self makeLabel:@"PASSWORD" size:10 bold:YES muted:YES];

    auto makeField = [&](NSString* ph, BOOL secret) -> NSTextField* {
        NSTextField* f = secret ? [[NSSecureTextField alloc] initWithFrame:NSZeroRect]
                                : [[NSTextField alloc] initWithFrame:NSZeroRect];
        f.translatesAutoresizingMaskIntoConstraints = NO;
        f.placeholderString = ph;
        f.target = self;
        f.action = @selector(onSignInOrConnect:);
        return f;
    };

    _editName = makeField(@"e.g. Home Server", NO);
    _editAddr = makeField(@"e.g. home.example.ts.net:8459", NO);
    _editUser = makeField(@"Username", NO);
    _editPass = (NSSecureTextField*)makeField(@"Password", YES);

    _chkRemember = [NSButton checkboxWithTitle:@"Remember password (encrypted)" target:nil action:nil];
    _chkRemember.translatesAutoresizingMaskIntoConstraints = NO;
    _chkRemember.state = NSControlStateValueOn;

    NSButton* btnSave = [self makeButton:@"Save" action:@selector(onSaveProfile:) primary:NO];
    _btnConnect = [self makeButton:@"Sign In" action:@selector(onSignInOrConnect:) primary:YES];

    [editorCard addSubview:editHdr];
    [editorCard addSubview:_kindSegment];
    [editorCard addSubview:lName];
    [editorCard addSubview:_lblAddr];
    [editorCard addSubview:_editName];
    [editorCard addSubview:_editAddr];
    [editorCard addSubview:_lblUser];
    [editorCard addSubview:_lblPass];
    [editorCard addSubview:_editUser];
    [editorCard addSubview:_editPass];
    [editorCard addSubview:_chkRemember];
    [editorCard addSubview:btnSave];
    [editorCard addSubview:_btnConnect];

    [NSLayoutConstraint activateConstraints:@[
        [editHdr.topAnchor constraintEqualToAnchor:editorCard.topAnchor constant:16],
        [editHdr.leadingAnchor constraintEqualToAnchor:editorCard.leadingAnchor constant:16],
        [_kindSegment.centerYAnchor constraintEqualToAnchor:editHdr.centerYAnchor],
        [_kindSegment.trailingAnchor constraintEqualToAnchor:editorCard.trailingAnchor constant:-16],

        [lName.topAnchor constraintEqualToAnchor:editHdr.bottomAnchor constant:16],
        [lName.leadingAnchor constraintEqualToAnchor:editorCard.leadingAnchor constant:16],
        [lName.widthAnchor constraintEqualToAnchor:editorCard.widthAnchor multiplier:0.42 constant:-22],

        [_lblAddr.topAnchor constraintEqualToAnchor:lName.topAnchor],
        [_lblAddr.leadingAnchor constraintEqualToAnchor:lName.trailingAnchor constant:14],
        [_lblAddr.trailingAnchor constraintEqualToAnchor:editorCard.trailingAnchor constant:-16],

        [_editName.topAnchor constraintEqualToAnchor:lName.bottomAnchor constant:4],
        [_editName.leadingAnchor constraintEqualToAnchor:lName.leadingAnchor],
        [_editName.trailingAnchor constraintEqualToAnchor:lName.trailingAnchor],

        [_editAddr.topAnchor constraintEqualToAnchor:_lblAddr.bottomAnchor constant:4],
        [_editAddr.leadingAnchor constraintEqualToAnchor:_lblAddr.leadingAnchor],
        [_editAddr.trailingAnchor constraintEqualToAnchor:_lblAddr.trailingAnchor],

        [_lblUser.topAnchor constraintEqualToAnchor:_editName.bottomAnchor constant:12],
        [_lblUser.leadingAnchor constraintEqualToAnchor:lName.leadingAnchor],
        [_lblUser.trailingAnchor constraintEqualToAnchor:lName.trailingAnchor],

        [_lblPass.topAnchor constraintEqualToAnchor:_lblUser.topAnchor],
        [_lblPass.leadingAnchor constraintEqualToAnchor:_lblAddr.leadingAnchor],
        [_lblPass.trailingAnchor constraintEqualToAnchor:_lblAddr.trailingAnchor],

        [_editUser.topAnchor constraintEqualToAnchor:_lblUser.bottomAnchor constant:4],
        [_editUser.leadingAnchor constraintEqualToAnchor:_lblUser.leadingAnchor],
        [_editUser.trailingAnchor constraintEqualToAnchor:_lblUser.trailingAnchor],

        [_editPass.topAnchor constraintEqualToAnchor:_lblPass.bottomAnchor constant:4],
        [_editPass.leadingAnchor constraintEqualToAnchor:_lblPass.leadingAnchor],
        [_editPass.trailingAnchor constraintEqualToAnchor:_lblPass.trailingAnchor],

        [_chkRemember.topAnchor constraintEqualToAnchor:_editPass.bottomAnchor constant:14],
        [_chkRemember.leadingAnchor constraintEqualToAnchor:editorCard.leadingAnchor constant:16],
        [_chkRemember.bottomAnchor constraintEqualToAnchor:editorCard.bottomAnchor constant:-16],

        [_btnConnect.centerYAnchor constraintEqualToAnchor:_chkRemember.centerYAnchor],
        [_btnConnect.trailingAnchor constraintEqualToAnchor:editorCard.trailingAnchor constant:-16],
        [_btnConnect.widthAnchor constraintGreaterThanOrEqualToConstant:110],

        [btnSave.centerYAnchor constraintEqualToAnchor:_chkRemember.centerYAnchor],
        [btnSave.trailingAnchor constraintEqualToAnchor:_btnConnect.leadingAnchor constant:-8],
        [btnSave.widthAnchor constraintGreaterThanOrEqualToConstant:76],
    ]];

    // ---- Connections Card ----
    _lblConnsHeader = [self makeLabel:@"Remote Connections" size:13 bold:YES muted:NO];
    _editFilter = [[NSTextField alloc] initWithFrame:NSZeroRect];
    _editFilter.translatesAutoresizingMaskIntoConstraints = NO;
    _editFilter.placeholderString = @"Search connections...";
    _editFilter.delegate = self; // Live filtering via controlTextDidChange:

    _connScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    _connScroll.translatesAutoresizingMaskIntoConstraints = NO;
    _connScroll.hasVerticalScroller = YES;
    _connScroll.drawsBackground = NO;
    _connScroll.borderType = NSNoBorder;

    _connTable = [[NSTableView alloc] initWithFrame:NSZeroRect];
    _connTable.backgroundColor = [NSColor clearColor];
    _connTable.headerView = nil;
    _connTable.rowHeight = 44;
    _connTable.intercellSpacing = NSMakeSize(0, 6);
    NSTableColumn* cCol = [[NSTableColumn alloc] initWithIdentifier:@"conn"];
    cCol.resizingMask = NSTableColumnAutoresizingMask;
    [_connTable addTableColumn:cCol];
    _connTable.dataSource = self;
    _connTable.delegate = self;
    _connTable.doubleAction = @selector(onLaunchGuacConnection:);
    _connTable.target = self;
    _connScroll.documentView = _connTable;

    _lblConnsEmpty = [self makeLabel:@"Sign in to an Apache Guacamole server above to browse your remote desktops." size:12 bold:NO muted:YES];
    _lblConnsEmpty.alignment = NSTextAlignmentCenter;

    _btnOpenConn = [self makeButton:@"Connect Selected" action:@selector(onLaunchGuacConnection:) primary:NO];
    _btnOpenConn.bezelColor = kAccentColor();
    _btnOpenConn.enabled = NO;

    NSString* portStr = _config.isPortableLocation()
        ? @"Portable · omg-desktop.json"
        : @"Profile · ~/Library/Application Support/OpenMobileGuac";
    NSTextField* lPort = [self makeLabel:portStr size:11 bold:NO muted:YES];

    [connsCard addSubview:_lblConnsHeader];
    [connsCard addSubview:_editFilter];
    [connsCard addSubview:_connScroll];
    [connsCard addSubview:_lblConnsEmpty];
    [connsCard addSubview:_btnOpenConn];
    [connsCard addSubview:lPort];

    [NSLayoutConstraint activateConstraints:@[
        [_lblConnsHeader.topAnchor constraintEqualToAnchor:connsCard.topAnchor constant:16],
        [_lblConnsHeader.leadingAnchor constraintEqualToAnchor:connsCard.leadingAnchor constant:16],

        [_editFilter.centerYAnchor constraintEqualToAnchor:_lblConnsHeader.centerYAnchor],
        [_editFilter.trailingAnchor constraintEqualToAnchor:connsCard.trailingAnchor constant:-16],
        [_editFilter.widthAnchor constraintEqualToConstant:220],

        [_connScroll.topAnchor constraintEqualToAnchor:_lblConnsHeader.bottomAnchor constant:12],
        [_connScroll.leadingAnchor constraintEqualToAnchor:connsCard.leadingAnchor constant:12],
        [_connScroll.trailingAnchor constraintEqualToAnchor:connsCard.trailingAnchor constant:-12],
        [_connScroll.bottomAnchor constraintEqualToAnchor:_btnOpenConn.topAnchor constant:-12],

        [_lblConnsEmpty.centerXAnchor constraintEqualToAnchor:_connScroll.centerXAnchor],
        [_lblConnsEmpty.centerYAnchor constraintEqualToAnchor:_connScroll.centerYAnchor],
        [_lblConnsEmpty.widthAnchor constraintLessThanOrEqualToAnchor:_connScroll.widthAnchor constant:-32],

        [_btnOpenConn.leadingAnchor constraintEqualToAnchor:connsCard.leadingAnchor constant:16],
        [_btnOpenConn.bottomAnchor constraintEqualToAnchor:connsCard.bottomAnchor constant:-14],

        [lPort.centerYAnchor constraintEqualToAnchor:_btnOpenConn.centerYAnchor],
        [lPort.trailingAnchor constraintEqualToAnchor:connsCard.trailingAnchor constant:-16],
    ]];

    // ---- Top-Level Launcher Auto Layout ----
    [NSLayoutConstraint activateConstraints:@[
        [sidebarCard.topAnchor constraintEqualToAnchor:_launcherView.topAnchor constant:16],
        [sidebarCard.leadingAnchor constraintEqualToAnchor:_launcherView.leadingAnchor constant:16],
        [sidebarCard.bottomAnchor constraintEqualToAnchor:_lblStatus.topAnchor constant:-10],
        [sidebarCard.widthAnchor constraintEqualToConstant:275],

        [editorCard.topAnchor constraintEqualToAnchor:_launcherView.topAnchor constant:16],
        [editorCard.leadingAnchor constraintEqualToAnchor:sidebarCard.trailingAnchor constant:14],
        [editorCard.trailingAnchor constraintEqualToAnchor:_launcherView.trailingAnchor constant:-16],

        [connsCard.topAnchor constraintEqualToAnchor:editorCard.bottomAnchor constant:14],
        [connsCard.leadingAnchor constraintEqualToAnchor:editorCard.leadingAnchor],
        [connsCard.trailingAnchor constraintEqualToAnchor:editorCard.trailingAnchor],
        [connsCard.bottomAnchor constraintEqualToAnchor:sidebarCard.bottomAnchor],

        [_lblStatus.leadingAnchor constraintEqualToAnchor:_launcherView.leadingAnchor constant:18],
        [_lblStatus.trailingAnchor constraintEqualToAnchor:_launcherView.trailingAnchor constant:-18],
        [_lblStatus.bottomAnchor constraintEqualToAnchor:_launcherView.bottomAnchor constant:-12],
    ]];
}

- (void)buildSessionUi
{
    _sessionView = [[NSView alloc] initWithFrame:_window.contentView.bounds];
    _sessionView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    NSView* bar = [[NSView alloc] initWithFrame:NSZeroRect];
    bar.translatesAutoresizingMaskIntoConstraints = NO;
    bar.wantsLayer = YES;
    bar.layer.backgroundColor = omgColor(22, 26, 34).CGColor;

    NSButton* bBack = [self makeButton:@"← Servers" action:@selector(onBackToServers:) primary:NO];
    NSButton* bReconn = [self makeButton:@"Reconnect" action:@selector(onReconnect:) primary:NO];
    _btnSpeed = [self makeButton:@"Speed" action:@selector(onToggleSpeed:) primary:NO];
    _btnCas = [self makeButton:@"CAS: Crisp" action:@selector(onToggleCas:) primary:NO];
    _btnSwapCmd = [self makeButton:@"Cmd→Ctrl" action:@selector(onToggleSwapCmd:) primary:NO];
    _btnScale = [self makeButton:@"Fit" action:@selector(onToggleScale:) primary:NO];
    NSButton* bCad = [self makeButton:@"Ctrl+Alt+Del" action:@selector(onSendCad:) primary:NO];
    NSButton* bFs = [self makeButton:@"Fullscreen" action:@selector(onToggleFullscreen:) primary:NO];

    _btnSpeed.toolTip = @"Toggle Speed (low latency + Lossless Text Settle) vs Quality mode";
    _btnCas.toolTip = @"Cycle Metal AMD FidelityFX CAS sharpening (Crisp / Max / Off)";
    _btnSwapCmd.toolTip = @"Map macOS Command key to remote Ctrl for Windows/Linux shortcuts";
    _btnScale.toolTip = @"Toggle aspect-preserving Fit vs 1:1 native pixels";

    _lblStats = [self makeLabel:@"" size:11 bold:NO muted:YES];
    _lblStats.alignment = NSTextAlignmentRight;
    _lblStats.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];

    NSStackView* leftBtns = [NSStackView stackViewWithViews:@[bBack, bReconn, _btnSpeed, _btnCas, _btnSwapCmd, _btnScale, bCad, bFs]];
    leftBtns.translatesAutoresizingMaskIntoConstraints = NO;
    leftBtns.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    leftBtns.spacing = 6;

    [bar addSubview:leftBtns];
    [bar addSubview:_lblStats];

    _metalView = [[OmgMetalView alloc] initWithFrame:NSZeroRect device:MTLCreateSystemDefaultDevice()];
    _metalView.translatesAutoresizingMaskIntoConstraints = NO;

    __weak OmgAppDelegate* weakSelf = self;
    _metalView.onResizeBackingSize = ^(int widthPx, int heightPx, int dpi) {
        __strong OmgAppDelegate* s = weakSelf;
        if (s && s->_session) {
            s->_session->sendResize(widthPx, heightPx, dpi);
        }
    };

    [_sessionView addSubview:bar];
    [_sessionView addSubview:_metalView];

    [NSLayoutConstraint activateConstraints:@[
        [bar.topAnchor constraintEqualToAnchor:_sessionView.topAnchor],
        [bar.leadingAnchor constraintEqualToAnchor:_sessionView.leadingAnchor],
        [bar.trailingAnchor constraintEqualToAnchor:_sessionView.trailingAnchor],
        [bar.heightAnchor constraintEqualToConstant:42],

        [leftBtns.leadingAnchor constraintEqualToAnchor:bar.leadingAnchor constant:10],
        [leftBtns.centerYAnchor constraintEqualToAnchor:bar.centerYAnchor],

        [_lblStats.leadingAnchor constraintGreaterThanOrEqualToAnchor:leftBtns.trailingAnchor constant:10],
        [_lblStats.trailingAnchor constraintEqualToAnchor:bar.trailingAnchor constant:-12],
        [_lblStats.centerYAnchor constraintEqualToAnchor:bar.centerYAnchor],

        [_metalView.topAnchor constraintEqualToAnchor:bar.bottomAnchor],
        [_metalView.leadingAnchor constraintEqualToAnchor:_sessionView.leadingAnchor],
        [_metalView.trailingAnchor constraintEqualToAnchor:_sessionView.trailingAnchor],
        [_metalView.bottomAnchor constraintEqualToAnchor:_sessionView.bottomAnchor],
    ]];
}

- (void)setStatus:(const std::string&)text isError:(BOOL)isError
{
    _lblStatus.stringValue = toNS(text);
    _lblStatus.textColor = isError ? kDangerText() : kTextMuted();
}

- (void)updateEmptyStates
{
    const bool hasProfiles = !_config.profiles().empty();
    _lblProfilesEmpty.hidden = hasProfiles;
    _btnDelete.enabled = hasProfiles;

    const bool isVnc = (_editingKind == omg::ProfileKind::DirectVnc);
    _lblUser.hidden = isVnc;
    _editUser.hidden = isVnc;
    _editFilter.hidden = isVnc;
    _btnOpenConn.hidden = isVnc;

    const bool hasConns = !isVnc && !_filteredConns.empty();
    _connScroll.hidden = !hasConns;
    _lblConnsEmpty.hidden = hasConns;
    _btnOpenConn.enabled = hasConns;

    _lblConnsHeader.stringValue = isVnc ? @"Direct VNC Mode (RFB 3.8)" : @"Remote Connections";
    if (isVnc) {
        _lblConnsEmpty.stringValue = @"Direct VNC connects straight over TCP (TCP_NODELAY) with Tight/ZRLE,\nLossless Text Settle, and Metal CAS sharpening.\n\nEnter your VNC host:port above and click Connect VNC.";
    } else if (_allConns.empty()) {
        _lblConnsEmpty.stringValue = @"Sign in to an Apache Guacamole server above to browse your remote desktops.";
    } else {
        _lblConnsEmpty.stringValue = @"No connections match your search filter.";
    }
}

- (void)applyEditingKind:(omg::ProfileKind)kind
{
    _editingKind = kind;
    const bool isVnc = (kind == omg::ProfileKind::DirectVnc);
    _kindSegment.selectedSegment = isVnc ? 1 : 0;
    _lblAddr.stringValue = isVnc ? @"VNC HOST & PORT" : @"SERVER URL";
    _editAddr.placeholderString = isVnc ? @"e.g. 192.168.1.50:5900" : @"e.g. home.example.ts.net:8459";
    _lblPass.stringValue = isVnc ? @"VNC PASSWORD (OPTIONAL, MAX 8 CHARS)" : @"PASSWORD";
    _btnConnect.title = isVnc ? @"Connect VNC" : @"Sign In";
    [self updateEmptyStates];
}

- (void)loadProfileIntoEditor:(const omg::ServerProfile*)p
{
    if (!p) {
        _editName.stringValue = @"";
        _editAddr.stringValue = @"";
        _editUser.stringValue = @"";
        _editPass.stringValue = @"";
        _chkRemember.state = NSControlStateValueOn;
        [self applyEditingKind:omg::ProfileKind::Guacamole];
        return;
    }
    _editName.stringValue = toNS(p->name);
    _editAddr.stringValue = toNS(p->address);
    _editUser.stringValue = toNS(p->username);
    _editPass.stringValue = toNS(p->password);
    _chkRemember.state = p->rememberPassword ? NSControlStateValueOn : NSControlStateValueOff;
    [self applyEditingKind:p->kind];
}

- (void)updateSessionToolbar
{
    const auto& p = _config.prefs();
    _btnSpeed.title = p.speedMode ? @"Speed" : @"Quality";
    _btnCas.title = p.casSharpness == 2 ? @"CAS: Max" : (p.casSharpness == 1 ? @"CAS: Crisp" : @"CAS: Off");
    _btnSwapCmd.title = p.macSwapCmdCtrl ? @"Cmd→Ctrl: On" : @"Cmd→Ctrl: Off";
    _btnScale.title = p.scaleFit ? @"Fit" : @"1:1";
    _metalView.casLevel = p.casSharpness;
    _metalView.scaleFit = p.scaleFit;
    _metalView.swapCmdCtrl = p.macSwapCmdCtrl;
    _metalView.needsDisplay = YES;
}

- (void)onKindSegmentChanged:(id)sender
{
    (void)sender;
    [self applyEditingKind:(_kindSegment.selectedSegment == 1)
                               ? omg::ProfileKind::DirectVnc
                               : omg::ProfileKind::Guacamole];
}

- (void)onNewGuac:(id)sender
{
    (void)sender;
    _selectedProfileId.clear();
    omg::ServerProfile blank;
    blank.kind = omg::ProfileKind::Guacamole;
    [self loadProfileIntoEditor:&blank];
    [self setStatus:"Enter your Guacamole URL and credentials, then press Return." isError:NO];
    [_window makeFirstResponder:_editAddr];
}

- (void)onNewVnc:(id)sender
{
    (void)sender;
    _selectedProfileId.clear();
    omg::ServerProfile blank;
    blank.kind = omg::ProfileKind::DirectVnc;
    [self loadProfileIntoEditor:&blank];
    [self setStatus:"Enter your VNC host:port and optional password, then press Return." isError:NO];
    [_window makeFirstResponder:_editAddr];
}

- (void)onSaveProfile:(id)sender
{
    (void)sender;
    const std::string addr = omg::trim(fromNS(_editAddr.stringValue));
    if (addr.empty()) {
        [self setStatus:"Please enter a server address first." isError:YES];
        [_window makeFirstResponder:_editAddr];
        return;
    }
    omg::ServerProfile p;
    p.id = _selectedProfileId.empty() ? generateId() : _selectedProfileId;
    p.kind = _editingKind;
    p.name = omg::trim(fromNS(_editName.stringValue));
    if (p.name.empty()) p.name = addr;
    p.address = addr;
    p.username = (_editingKind == omg::ProfileKind::DirectVnc) ? "" : omg::trim(fromNS(_editUser.stringValue));
    p.password = fromNS(_editPass.stringValue);
    p.rememberPassword = (_chkRemember.state == NSControlStateValueOn);
    _config.upsertProfile(p);
    _selectedProfileId = p.id;
    _config.save(_config.activePath());
    [_profileTable reloadData];
    [self updateEmptyStates];
    [self setStatus:("Saved profile '" + p.name + "' to portable config.") isError:NO];
}

- (void)onDeleteProfile:(id)sender
{
    (void)sender;
    if (_selectedProfileId.empty()) return;
    const omg::ServerProfile* p = _config.findProfile(_selectedProfileId);
    const std::string label = p ? p->name : _selectedProfileId;

    NSAlert* confirm = [[NSAlert alloc] init];
    confirm.messageText = @"Delete Saved Server?";
    confirm.informativeText = toNS("Remove '" + label + "' from omg-desktop.json?");
    [confirm addButtonWithTitle:@"Delete"];
    [confirm addButtonWithTitle:@"Cancel"];
    if ([confirm runModal] != NSAlertFirstButtonReturn) return;

    _config.removeProfile(_selectedProfileId);
    _config.save(_config.activePath());
    _selectedProfileId.clear();
    [_profileTable reloadData];
    if (!_config.profiles().empty()) {
        _selectedProfileId = _config.profiles()[0].id;
        [self loadProfileIntoEditor:&_config.profiles()[0]];
    } else {
        [self loadProfileIntoEditor:nullptr];
    }
    [self updateEmptyStates];
}

- (void)startSignInWithExtraFields:(const std::vector<std::pair<std::string, std::string>>&)extraFields
{
    omg::ServerProfile* p = _config.findProfile(_selectedProfileId);
    if (!p) return;

    if (_authThread.joinable()) {
        _authThread.join();
    }

    const omg::ServerProfile snap = *p;
    [self setStatus:("Signing in to " + snap.address + "...") isError:NO];
    _btnConnect.enabled = NO;

    __weak OmgAppDelegate* weakSelf = self;
    _authThread = std::thread([weakSelf, snap, extraFields]() {
        __strong OmgAppDelegate* s = weakSelf;
        if (!s || s->_shuttingDown.load()) return;

        std::string err;
        const std::string resolved = omg::resolveGuacServerUrl(s->_http, snap.address, err);
        omg::GuacAuthSession auth;
        std::vector<omg::GuacConnectionItem> conns;
        bool ok = false;
        bool needsMfa = false;
        std::vector<omg::GuacMfaField> mfaFields;

        if (resolved.empty()) {
            err = "Server probe failed: " + err;
        } else {
            std::vector<std::pair<std::string, std::string>> fields = {
                {"username", snap.username},
                {"password", snap.password},
            };
            for (const auto& kv : extraFields) fields.push_back(kv);

            const auto loginRes = omg::guacLogin(s->_http, resolved, fields);
            if (!loginRes.ok) {
                err = loginRes.errorMessage;
                needsMfa = loginRes.needsMoreInput;
                mfaFields = loginRes.expectedFields;
            } else {
                const auto treeRes = omg::guacFetchConnections(s->_http, loginRes.session);
                if (!treeRes.ok) {
                    err = treeRes.errorMessage;
                } else {
                    ok = true;
                    auth = loginRes.session;
                    conns = treeRes.items;
                }
            }
        }

        if (s->_shuttingDown.load()) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* ms = weakSelf;
            if (!ms || ms->_shuttingDown.load()) return;
            ms->_btnConnect.enabled = YES;
            if (!ok) {
                if (needsMfa && !mfaFields.empty()) {
                    std::vector<std::pair<std::string, std::string>> entered;
                    for (const auto& f : mfaFields) {
                        if (f.name == "username" || f.name == "password") continue;
                        NSAlert* alert = [[NSAlert alloc] init];
                        alert.messageText = @"Two-Factor Verification";
                        alert.informativeText = toNS("Enter verification code (" + f.name + "):");
                        NSTextField* input = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 260, 24)];
                        alert.accessoryView = input;
                        [alert addButtonWithTitle:@"Verify"];
                        [alert addButtonWithTitle:@"Cancel"];
                        if ([alert runModal] == NSAlertFirstButtonReturn) {
                            entered.emplace_back(f.name, omg::trim(fromNS(input.stringValue)));
                        } else {
                            [ms setStatus:"Verification cancelled." isError:YES];
                            return;
                        }
                    }
                    if (!entered.empty()) {
                        [ms startSignInWithExtraFields:entered];
                        return;
                    }
                }
                [ms setStatus:("Sign-in error: " + err) isError:YES];
                return;
            }
            ms->_activeAuth = auth;
            ms->_allConns = conns;
            [ms applyConnectionFilter];
            [ms setStatus:("Signed in as " + ms->_activeAuth.username + " — double-click a connection to open.") isError:NO];
        });
    });
}

- (void)onSignInOrConnect:(id)sender
{
    [self onSaveProfile:sender];
    omg::ServerProfile* p = _config.findProfile(_selectedProfileId);
    if (!p) return;

    if (p->kind == omg::ProfileKind::DirectVnc) {
        [self startDirectVnc:*p];
        return;
    }
    [self startSignInWithExtraFields:{}];
}

- (void)controlTextDidChange:(NSNotification*)notification
{
    if (notification.object == _editFilter) {
        [self applyConnectionFilter];
    }
}

- (void)applyConnectionFilter
{
    const std::string q = omg::toLowerAscii(omg::trim(fromNS(_editFilter.stringValue)));
    _filteredConns.clear();
    for (const auto& c : _allConns) {
        const std::string hay = omg::toLowerAscii(c.name + " " + c.protocol + " " + c.groupPath);
        if (q.empty() || hay.find(q) != std::string::npos) {
            _filteredConns.push_back(c);
        }
    }
    [_connTable reloadData];
    if (!_filteredConns.empty()) {
        [_connTable selectRowIndexes:[NSIndexSet indexSetWithIndex:0] byExtendingSelection:NO];
    }
    [self updateEmptyStates];
}

- (omg::SessionCallbacks)makeSessionCallbacks
{
    __weak OmgAppDelegate* weakSelf = self;
    omg::SessionCallbacks cbs;
    cbs.onFrameReady = [weakSelf]() {
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* s = weakSelf;
            if (s) s->_metalView.needsDisplay = YES;
        });
    };
    cbs.onStateChanged = [weakSelf](omg::SessionState state, const std::string& msg) {
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* s = weakSelf;
            if (!s || s->_shuttingDown.load()) return;
            s->_lblStats.stringValue = toNS(msg);
            if (state == omg::SessionState::Error) {
                [s onBackToServers:nil];
                [s setStatus:("Error: " + msg) isError:YES];
                NSAlert* a = [[NSAlert alloc] init];
                a.messageText = @"Connection Error";
                a.informativeText = toNS(msg);
                [a runModal];
            }
        });
    };
    cbs.onClipboard = [weakSelf](const std::string& text) {
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* s = weakSelf;
            if (!s || !s->_config.prefs().syncClipboard) return;
            s->_lastRemoteClip = text;
            NSPasteboard* pb = [NSPasteboard generalPasteboard];
            [pb clearContents];
            [pb setString:toNS(text) forType:NSPasteboardTypeString];
            s->_lastPasteboardCount = pb.changeCount;
        });
    };
    cbs.onDesktopName = [weakSelf](const std::string& name) {
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* s = weakSelf;
            if (s && !name.empty()) s->_window.title = toNS("OMG Desktop — " + name);
        });
    };
    return cbs;
}

- (void)connectGuacWithBackingResolution
{
    // Pass true Retina backing pixels + true DPI so Guacamole streams at native crisp resolution!
    const double scale = _window ? _window.backingScaleFactor : 2.0;
    const int cw = std::max(640, static_cast<int>(std::round(_metalView.bounds.size.width * scale)));
    const int ch = std::max(480, static_cast<int>(std::round(_metalView.bounds.size.height * scale)));
    const int dpi = static_cast<int>(std::round(96.0 * scale));

    auto guac = std::make_unique<omg::GuacSession>(_http, [self makeSessionCallbacks]);
    guac->connect(
        _activeAuth.baseUrl, _activeAuth.authToken, _lastGuacConn.id, _lastGuacConn.dataSource,
        cw, ch, dpi, _config.prefs().speedMode);
    _session = std::move(guac);
    _metalView.session = _session.get();
}

- (void)onLaunchGuacConnection:(id)sender
{
    (void)sender;
    const NSInteger row = _connTable.selectedRow;
    if (row < 0 || static_cast<size_t>(row) >= _filteredConns.size()) return;

    _lastSessionKind = omg::ProfileKind::Guacamole;
    _lastGuacConn = _filteredConns[static_cast<size_t>(row)];
    [self enterSessionViewWithTitle:_lastGuacConn.name];
    [self connectGuacWithBackingResolution];
}

- (void)startDirectVnc:(const omg::ServerProfile&)profile
{
    _lastSessionKind = omg::ProfileKind::DirectVnc;
    _lastVncProfile = profile;
    [self enterSessionViewWithTitle:profile.name];

    auto vnc = std::make_unique<omg::DirectVncSession>([self makeSessionCallbacks]);
    vnc->connect(profile.address, profile.password, _config.prefs().speedMode);
    _session = std::move(vnc);
    _metalView.session = _session.get();
}

- (void)enterSessionViewWithTitle:(const std::string&)title
{
    if (_session) {
        _session->disconnect();
        _session.reset();
    }
    _metalView.session = nullptr;
    [_metalView resetSessionState];
    _sessionView.frame = _window.contentView.bounds;
    _window.contentView = _sessionView;
    [_sessionView layoutSubtreeIfNeeded];
    _window.title = toNS("OMG Desktop — " + title);
    [self updateSessionToolbar];
    [_window makeFirstResponder:_metalView];
}

- (void)onBackToServers:(id)sender
{
    (void)sender;
    if (_session) {
        _session->disconnect();
        _session.reset();
    }
    _metalView.session = nullptr;
    _launcherView.frame = _window.contentView.bounds;
    _window.contentView = _launcherView;
    _window.title = @"OpenMobileGuac Desktop";
}

- (void)onReconnect:(id)sender
{
    (void)sender;
    if (_lastSessionKind == omg::ProfileKind::DirectVnc) {
        [self startDirectVnc:_lastVncProfile];
    } else if (!_lastGuacConn.id.empty() && !_activeAuth.authToken.empty()) {
        [self enterSessionViewWithTitle:_lastGuacConn.name];
        [self connectGuacWithBackingResolution];
    }
}

- (void)onToggleSpeed:(id)sender
{
    (void)sender;
    _config.prefs().speedMode = !_config.prefs().speedMode;
    _config.save(_config.activePath());
    if (_session) _session->setSpeedMode(_config.prefs().speedMode);
    [self updateSessionToolbar];
}

- (void)onToggleCas:(id)sender
{
    (void)sender;
    _config.prefs().casSharpness = (_config.prefs().casSharpness + 1) % 3;
    _config.save(_config.activePath());
    [self updateSessionToolbar];
}

- (void)onToggleSwapCmd:(id)sender
{
    (void)sender;
    _config.prefs().macSwapCmdCtrl = !_config.prefs().macSwapCmdCtrl;
    _config.save(_config.activePath());
    [self updateSessionToolbar];
}

- (void)onToggleScale:(id)sender
{
    (void)sender;
    _config.prefs().scaleFit = !_config.prefs().scaleFit;
    _config.save(_config.activePath());
    [self updateSessionToolbar];
}

- (void)onToggleFullscreen:(id)sender
{
    (void)sender;
    [_window toggleFullScreen:nil];
}

- (void)onSendCad:(id)sender
{
    (void)sender;
    if (!_session) return;
    _session->sendKey(omg::keysym::ControlL, true);
    _session->sendKey(omg::keysym::AltL, true);
    _session->sendKey(omg::keysym::Delete, true);
    _session->sendKey(omg::keysym::Delete, false);
    _session->sendKey(omg::keysym::AltL, false);
    _session->sendKey(omg::keysym::ControlL, false);
}

- (void)onTick:(NSTimer*)timer
{
    (void)timer;
    if (!_session || _window.contentView != _sessionView) return;

    const auto st = _session->stats();
    if (st.remoteWidth > 0 && st.remoteHeight > 0) {
        _lblStats.stringValue = [NSString stringWithFormat:@"%s  |  %.0f ms · %.0f fps  |  %dx%d",
            st.codecLabel.c_str(), st.rttMs, st.fps, st.remoteWidth, st.remoteHeight];
    }

    if (_config.prefs().syncClipboard) {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        if (pb.changeCount != _lastPasteboardCount) {
            _lastPasteboardCount = pb.changeCount;
            NSString* s = [pb stringForType:NSPasteboardTypeString];
            if (s && s.length > 0) {
                const std::string text = fromNS(s);
                if (text == _lastRemoteClip) {
                    _lastRemoteClip.clear();
                } else {
                    _lastRemoteClip.clear();
                    _session->sendClipboard(text);
                }
            }
        }
    }
}

// NSTableViewDataSource / Delegate with flagship dark card rows + colored protocol pills
- (NSInteger)numberOfRowsInTableView:(NSTableView*)tv
{
    if (tv == _profileTable) return static_cast<NSInteger>(_config.profiles().size());
    return static_cast<NSInteger>(_filteredConns.size());
}

- (NSView*)tableView:(NSTableView*)tv viewForTableColumn:(NSTableColumn*)col row:(NSInteger)row
{
    (void)col;
    NSView* container = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 200, 44)];
    container.wantsLayer = YES;
    container.layer.backgroundColor = kBgSurface2().CGColor;
    container.layer.borderColor = kBorderColor().CGColor;
    container.layer.borderWidth = 1.0;
    container.layer.cornerRadius = 8.0;

    NSString* badgeStr = @"GUAC";
    NSColor* badgeBg = kAccentSoft();
    NSColor* badgeFg = kAccentColor();
    NSString* titleStr = @"";
    NSString* subStr = @"";

    if (tv == _profileTable) {
        const auto& p = _config.profiles()[static_cast<size_t>(row)];
        const bool isVnc = (p.kind == omg::ProfileKind::DirectVnc);
        badgeStr = isVnc ? @"VNC" : @"GUAC";
        badgeBg = isVnc ? kSkySoft() : kAccentSoft();
        badgeFg = isVnc ? kSkyText() : kAccentColor();
        titleStr = toNS(p.name.empty() ? p.address : p.name);
        subStr = toNS(p.address);
    } else {
        const auto& c = _filteredConns[static_cast<size_t>(row)];
        const std::string pr = omg::toLowerAscii(c.protocol);
        std::string up = pr;
        for (char& ch : up) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        badgeStr = toNS(up);
        if (pr == "rdp") { badgeBg = kSkySoft(); badgeFg = kSkyText(); }
        else if (pr == "ssh" || pr == "telnet") { badgeBg = kAmberSoft(); badgeFg = kAmberText(); }
        titleStr = toNS(c.name);
        subStr = toNS(c.groupPath);
    }

    NSTextField* badge = [NSTextField labelWithString:badgeStr];
    badge.translatesAutoresizingMaskIntoConstraints = NO;
    badge.alignment = NSTextAlignmentCenter;
    badge.font = [NSFont boldSystemFontOfSize:10];
    badge.textColor = badgeFg;
    badge.wantsLayer = YES;
    badge.layer.backgroundColor = badgeBg.CGColor;
    badge.layer.cornerRadius = 5.0;

    NSTextField* title = [NSTextField labelWithString:titleStr];
    title.translatesAutoresizingMaskIntoConstraints = NO;
    title.font = [NSFont boldSystemFontOfSize:12];
    title.textColor = kTextPrimary();
    title.lineBreakMode = NSLineBreakByTruncatingTail;

    [container addSubview:badge];
    [container addSubview:title];

    if (subStr.length > 0) {
        NSTextField* sub = [NSTextField labelWithString:subStr];
        sub.translatesAutoresizingMaskIntoConstraints = NO;
        sub.font = [NSFont systemFontOfSize:10];
        sub.textColor = kTextMuted();
        sub.lineBreakMode = NSLineBreakByTruncatingTail;
        [container addSubview:sub];

        [NSLayoutConstraint activateConstraints:@[
            [badge.leadingAnchor constraintEqualToAnchor:container.leadingAnchor constant:10],
            [badge.centerYAnchor constraintEqualToAnchor:container.centerYAnchor],
            [badge.widthAnchor constraintEqualToConstant:44],
            [title.leadingAnchor constraintEqualToAnchor:badge.trailingAnchor constant:10],
            [title.trailingAnchor constraintEqualToAnchor:container.trailingAnchor constant:-10],
            [title.topAnchor constraintEqualToAnchor:container.topAnchor constant:7],
            [sub.leadingAnchor constraintEqualToAnchor:title.leadingAnchor],
            [sub.trailingAnchor constraintEqualToAnchor:title.trailingAnchor],
            [sub.topAnchor constraintEqualToAnchor:title.bottomAnchor constant:2],
        ]];
    } else {
        [NSLayoutConstraint activateConstraints:@[
            [badge.leadingAnchor constraintEqualToAnchor:container.leadingAnchor constant:10],
            [badge.centerYAnchor constraintEqualToAnchor:container.centerYAnchor],
            [badge.widthAnchor constraintEqualToConstant:44],
            [title.leadingAnchor constraintEqualToAnchor:badge.trailingAnchor constant:10],
            [title.trailingAnchor constraintEqualToAnchor:container.trailingAnchor constant:-10],
            [title.centerYAnchor constraintEqualToAnchor:container.centerYAnchor],
        ]];
    }
    return container;
}

- (void)tableViewSelectionDidChange:(NSNotification*)notification
{
    if (notification.object == _profileTable) {
        const NSInteger row = _profileTable.selectedRow;
        if (row >= 0 && static_cast<size_t>(row) < _config.profiles().size()) {
            const auto& p = _config.profiles()[static_cast<size_t>(row)];
            _selectedProfileId = p.id;
            [self loadProfileIntoEditor:&p];
        }
    }
}

@end

int main(int argc, const char* argv[])
{
    (void)argc;
    (void)argv;
    @autoreleasepool {
        NSApplication* app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        OmgAppDelegate* delegate = [[OmgAppDelegate alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
