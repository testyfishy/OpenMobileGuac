#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>

#import "macos/MetalView.h"

#include "core/ConfigStore.h"
#include "core/Keysyms.h"
#include "core/Utf8.h"
#include "net/GuacApi.h"
#include "net/GuacSession.h"
#include "net/HttpClient.h"
#include "net/RfbClient.h"

#include <chrono>
#include <cstdio>
#include <memory>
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

} // namespace

@interface OmgAppDelegate : NSObject <NSApplicationDelegate, NSTableViewDataSource, NSTableViewDelegate, NSWindowDelegate>
@end

@implementation OmgAppDelegate {
    NSWindow* _window;
    NSView* _launcherView;
    NSView* _sessionView;
    OmgMetalView* _metalView;

    // Launcher UI
    NSTableView* _profileTable;
    NSTableView* _connTable;
    NSTextField* _editName;
    NSTextField* _editAddr;
    NSTextField* _editUser;
    NSSecureTextField* _editPass;
    NSButton* _chkRemember;
    NSTextField* _editHeader;
    NSButton* _btnConnect;
    NSTextField* _editFilter;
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

    NSTimer* _uiTimer;
    NSInteger _lastPasteboardCount;
    std::string _lastRemoteClip;
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification
{
    (void)notification;
    _config.load(omg::ConfigStore::defaultPortablePath());
    _http.setConfigStore(&_config);
    _http.setTlsTrustPrompt([self](const std::string& hostKey, const std::string& fp, bool isMismatch) -> bool {
        __block bool accepted = false;
        dispatch_sync(dispatch_get_main_queue(), ^{
            NSAlert* alert = [[NSAlert alloc] init];
            alert.messageText = isMismatch ? @"TLS Certificate Mismatch!" : @"Trust Server Certificate?";
            alert.informativeText = [NSString stringWithFormat:@"%s\n\nSHA-256:\n%s\n\nTrust and pin in omg-desktop.json?",
                hostKey.c_str(), fp.c_str()];
            [alert addButtonWithTitle:@"Trust & Pin"];
            [alert addButtonWithTitle:@"Cancel"];
            accepted = ([alert runModal] == NSAlertFirstButtonReturn);
        });
        return accepted;
    });

    NSRect frame = NSMakeRect(0, 0, _config.prefs().windowWidth, _config.prefs().windowHeight);
    _window = [[NSWindow alloc]
        initWithContentRect:frame
                  styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                             | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
                    backing:NSBackingStoreBuffered
                      defer:NO];
    _window.title = @"OpenMobileGuac Desktop";
    _window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    _window.backgroundColor = [NSColor colorWithSRGBRed:0.043 green:0.055 blue:0.075 alpha:1.0];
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
        _editingKind = omg::ProfileKind::Guacamole;
        [self loadProfileIntoEditor:nullptr];
    }

    _lastPasteboardCount = [NSPasteboard generalPasteboard].changeCount;
    _uiTimer = [NSTimer scheduledTimerWithTimeInterval:0.4 target:self selector:@selector(onTick:) userInfo:nil repeats:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender
{
    (void)sender;
    return YES;
}

- (void)applicationWillTerminate:(NSNotification*)notification
{
    (void)notification;
    [_uiTimer invalidate];
    if (_session) {
        _session->disconnect();
        _session.reset();
    }
    _config.prefs().windowWidth = static_cast<int>(_window.frame.size.width);
    _config.prefs().windowHeight = static_cast<int>(_window.frame.size.height);
    _config.save(_config.activePath());
}

- (NSTextField*)makeLabel:(NSString*)text bold:(BOOL)bold
{
    NSTextField* lbl = [NSTextField labelWithString:text];
    lbl.textColor = [NSColor colorWithSRGBRed:0.94 green:0.96 blue:0.98 alpha:1.0];
    lbl.font = bold ? [NSFont boldSystemFontOfSize:13] : [NSFont systemFontOfSize:12];
    return lbl;
}

- (NSButton*)makeButton:(NSString*)title action:(SEL)sel
{
    NSButton* b = [NSButton buttonWithTitle:title target:self action:sel];
    b.bezelStyle = NSBezelStyleRounded;
    return b;
}

- (void)buildLauncherUi
{
    _launcherView = [[NSView alloc] initWithFrame:_window.contentView.bounds];
    _launcherView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    NSTextField* brand = [self makeLabel:[NSString stringWithFormat:@"OpenMobileGuac Desktop v%s", OMG_DESKTOP_VERSION] bold:YES];
    brand.frame = NSMakeRect(16, 770, 280, 24);
    brand.autoresizingMask = NSViewMinYMargin;
    [_launcherView addSubview:brand];

    NSScrollView* pScroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(16, 86, 270, 676)];
    pScroll.autoresizingMask = NSViewHeightSizable;
    pScroll.hasVerticalScroller = YES;
    pScroll.borderType = NSBezelBorder;

    _profileTable = [[NSTableView alloc] initWithFrame:pScroll.bounds];
    NSTableColumn* pCol = [[NSTableColumn alloc] initWithIdentifier:@"profile"];
    pCol.title = @"Saved Servers";
    pCol.width = 250;
    [_profileTable addTableColumn:pCol];
    _profileTable.dataSource = self;
    _profileTable.delegate = self;
    _profileTable.doubleAction = @selector(onSignInOrConnect:);
    _profileTable.target = self;
    pScroll.documentView = _profileTable;
    [_launcherView addSubview:pScroll];

    NSButton* btnAddG = [self makeButton:@"+ Guac" action:@selector(onNewGuac:)];
    btnAddG.frame = NSMakeRect(16, 46, 86, 28);
    [_launcherView addSubview:btnAddG];

    NSButton* btnAddV = [self makeButton:@"+ VNC" action:@selector(onNewVnc:)];
    btnAddV.frame = NSMakeRect(108, 46, 86, 28);
    [_launcherView addSubview:btnAddV];

    NSButton* btnDel = [self makeButton:@"Delete" action:@selector(onDeleteProfile:)];
    btnDel.frame = NSMakeRect(200, 46, 86, 28);
    [_launcherView addSubview:btnDel];

    // Right column
    const CGFloat rx = 308;
    _editHeader = [self makeLabel:@"Apache Guacamole Server" bold:YES];
    _editHeader.frame = NSMakeRect(rx, 770, 400, 24);
    _editHeader.autoresizingMask = NSViewMinYMargin;
    [_launcherView addSubview:_editHeader];

    NSTextField* lName = [self makeLabel:@"Label" bold:NO];
    lName.frame = NSMakeRect(rx, 742, 260, 18);
    lName.autoresizingMask = NSViewMinYMargin;
    [_launcherView addSubview:lName];

    NSTextField* lAddr = [self makeLabel:@"Address (URL or host:5900)" bold:NO];
    lAddr.frame = NSMakeRect(rx + 280, 742, 340, 18);
    lAddr.autoresizingMask = NSViewMinYMargin;
    [_launcherView addSubview:lAddr];

    _editName = [[NSTextField alloc] initWithFrame:NSMakeRect(rx, 714, 266, 24)];
    _editName.autoresizingMask = NSViewMinYMargin;
    [_launcherView addSubview:_editName];

    _editAddr = [[NSTextField alloc] initWithFrame:NSMakeRect(rx + 280, 714, 420, 24)];
    _editAddr.autoresizingMask = NSViewMinYMargin | NSViewWidthSizable;
    [_launcherView addSubview:_editAddr];

    NSTextField* lUser = [self makeLabel:@"Username" bold:NO];
    lUser.frame = NSMakeRect(rx, 686, 260, 18);
    lUser.autoresizingMask = NSViewMinYMargin;
    [_launcherView addSubview:lUser];

    NSTextField* lPass = [self makeLabel:@"Password" bold:NO];
    lPass.frame = NSMakeRect(rx + 280, 686, 260, 18);
    lPass.autoresizingMask = NSViewMinYMargin;
    [_launcherView addSubview:lPass];

    _editUser = [[NSTextField alloc] initWithFrame:NSMakeRect(rx, 658, 266, 24)];
    _editUser.autoresizingMask = NSViewMinYMargin;
    [_launcherView addSubview:_editUser];

    _editPass = [[NSSecureTextField alloc] initWithFrame:NSMakeRect(rx + 280, 658, 420, 24)];
    _editPass.autoresizingMask = NSViewMinYMargin | NSViewWidthSizable;
    [_launcherView addSubview:_editPass];

    _chkRemember = [NSButton checkboxWithTitle:@"Remember password (encrypted)" target:nil action:nil];
    _chkRemember.state = NSControlStateValueOn;
    _chkRemember.frame = NSMakeRect(rx, 622, 260, 22);
    _chkRemember.autoresizingMask = NSViewMinYMargin;
    [_launcherView addSubview:_chkRemember];

    NSButton* btnSave = [self makeButton:@"Save Profile" action:@selector(onSaveProfile:)];
    btnSave.frame = NSMakeRect(rx + 430, 618, 125, 28);
    btnSave.autoresizingMask = NSViewMinYMargin | NSViewMinXMargin;
    [_launcherView addSubview:btnSave];

    _btnConnect = [self makeButton:@"Sign In" action:@selector(onSignInOrConnect:)];
    _btnConnect.frame = NSMakeRect(rx + 565, 618, 135, 28);
    _btnConnect.autoresizingMask = NSViewMinYMargin | NSViewMinXMargin;
    [_launcherView addSubview:_btnConnect];

    NSTextField* lConns = [self makeLabel:@"Remote Connections (double-click to open)" bold:YES];
    lConns.frame = NSMakeRect(rx, 578, 360, 22);
    lConns.autoresizingMask = NSViewMinYMargin;
    [_launcherView addSubview:lConns];

    _editFilter = [[NSTextField alloc] initWithFrame:NSMakeRect(rx + 490, 576, 210, 24)];
    _editFilter.placeholderString = @"Filter connections...";
    _editFilter.autoresizingMask = NSViewMinYMargin | NSViewMinXMargin;
    _editFilter.target = self;
    _editFilter.action = @selector(onFilterChanged:);
    [_launcherView addSubview:_editFilter];

    NSScrollView* cScroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(rx, 86, 700, 482)];
    cScroll.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    cScroll.hasVerticalScroller = YES;
    cScroll.borderType = NSBezelBorder;

    _connTable = [[NSTableView alloc] initWithFrame:cScroll.bounds];
    NSTableColumn* cCol = [[NSTableColumn alloc] initWithIdentifier:@"conn"];
    cCol.title = @"Connections";
    cCol.width = 660;
    [_connTable addTableColumn:cCol];
    _connTable.dataSource = self;
    _connTable.delegate = self;
    _connTable.doubleAction = @selector(onLaunchGuacConnection:);
    _connTable.target = self;
    cScroll.documentView = _connTable;
    [_launcherView addSubview:cScroll];

    NSButton* btnOpen = [self makeButton:@"Open Selected Connection" action:@selector(onLaunchGuacConnection:)];
    btnOpen.frame = NSMakeRect(rx, 46, 210, 28);
    [_launcherView addSubview:btnOpen];

    NSString* portStr = _config.isPortableLocation()
        ? @"Portable · omg-desktop.json"
        : @"Profile · ~/Library/Application Support/OpenMobileGuac";
    NSTextField* lPort = [self makeLabel:portStr bold:NO];
    lPort.textColor = [NSColor secondaryLabelColor];
    lPort.frame = NSMakeRect(rx + 225, 50, 460, 20);
    lPort.autoresizingMask = NSViewWidthSizable;
    [_launcherView addSubview:lPort];

    _lblStatus = [self makeLabel:@"Ready — add your Apache Guacamole server or Direct VNC host." bold:NO];
    _lblStatus.textColor = [NSColor secondaryLabelColor];
    _lblStatus.frame = NSMakeRect(16, 12, 1240, 22);
    _lblStatus.autoresizingMask = NSViewWidthSizable;
    [_launcherView addSubview:_lblStatus];
}

- (void)buildSessionUi
{
    NSRect bounds = _window.contentView.bounds;
    _sessionView = [[NSView alloc] initWithFrame:bounds];
    _sessionView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    const CGFloat barH = 38;
    NSView* bar = [[NSView alloc] initWithFrame:NSMakeRect(0, bounds.size.height - barH, bounds.size.width, barH)];
    bar.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
    [_sessionView addSubview:bar];

    CGFloat x = 8;
    auto addTb = [&](NSString* title, SEL sel, CGFloat w) -> NSButton* {
        NSButton* b = [self makeButton:title action:sel];
        b.frame = NSMakeRect(x, 5, w, 28);
        [bar addSubview:b];
        x += w + 6;
        return b;
    };

    addTb(@"← Servers", @selector(onBackToServers:), 92);
    addTb(@"Reconnect", @selector(onReconnect:), 88);
    _btnSpeed = addTb(@"Mode: Speed", @selector(onToggleSpeed:), 108);
    _btnCas = addTb(@"CAS: Crisp", @selector(onToggleCas:), 92);
    _btnSwapCmd = addTb(@"Cmd→Ctrl", @selector(onToggleSwapCmd:), 94);
    _btnScale = addTb(@"Scale: Fit", @selector(onToggleScale:), 88);
    addTb(@"Ctrl+Alt+Del", @selector(onSendCad:), 102);

    _lblStats = [self makeLabel:@"" bold:NO];
    _lblStats.alignment = NSTextAlignmentRight;
    _lblStats.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
    _lblStats.frame = NSMakeRect(x + 8, 9, std::max<CGFloat>(100, bounds.size.width - x - 18), 20);
    _lblStats.autoresizingMask = NSViewWidthSizable;
    [bar addSubview:_lblStats];

    _metalView = [[OmgMetalView alloc]
        initWithFrame:NSMakeRect(0, 0, bounds.size.width, bounds.size.height - barH)
               device:MTLCreateSystemDefaultDevice()];
    _metalView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [_sessionView addSubview:_metalView];
}

- (void)loadProfileIntoEditor:(const omg::ServerProfile*)p
{
    if (!p) {
        _editingKind = omg::ProfileKind::Guacamole;
        _editHeader.stringValue = @"New Apache Guacamole Server";
        _editName.stringValue = @"";
        _editAddr.stringValue = @"";
        _editUser.stringValue = @"";
        _editPass.stringValue = @"";
        _chkRemember.state = NSControlStateValueOn;
        _btnConnect.title = @"Sign In";
        return;
    }
    _editingKind = p->kind;
    _editHeader.stringValue = (p->kind == omg::ProfileKind::DirectVnc)
        ? @"Direct VNC Host (RFB 3.8)"
        : @"Apache Guacamole Server";
    _editName.stringValue = toNS(p->name);
    _editAddr.stringValue = toNS(p->address);
    _editUser.stringValue = toNS(p->username);
    _editPass.stringValue = toNS(p->password);
    _chkRemember.state = p->rememberPassword ? NSControlStateValueOn : NSControlStateValueOff;
    _btnConnect.title = (p->kind == omg::ProfileKind::DirectVnc) ? @"Connect VNC" : @"Sign In";
}

- (void)updateSessionToolbar
{
    const auto& p = _config.prefs();
    _btnSpeed.title = p.speedMode ? @"Mode: Speed" : @"Mode: Quality";
    _btnCas.title = p.casSharpness == 2 ? @"CAS: Max" : (p.casSharpness == 1 ? @"CAS: Crisp" : @"CAS: Off");
    _btnSwapCmd.title = p.macSwapCmdCtrl ? @"Cmd→Ctrl: On" : @"Cmd→Ctrl: Off";
    _btnScale.title = p.scaleFit ? @"Scale: Fit" : @"Scale: 1:1";
    _metalView.casLevel = p.casSharpness;
    _metalView.scaleFit = p.scaleFit;
    _metalView.swapCmdCtrl = p.macSwapCmdCtrl;
    _metalView.needsDisplay = YES;
}

- (void)onNewGuac:(id)sender
{
    (void)sender;
    _selectedProfileId.clear();
    omg::ServerProfile blank;
    blank.kind = omg::ProfileKind::Guacamole;
    blank.name = "Home Guacamole";
    [self loadProfileIntoEditor:&blank];
    _lblStatus.stringValue = @"Enter your Guacamole URL and credentials, then click Sign In.";
}

- (void)onNewVnc:(id)sender
{
    (void)sender;
    _selectedProfileId.clear();
    omg::ServerProfile blank;
    blank.kind = omg::ProfileKind::DirectVnc;
    blank.name = "Dell Precision (VNC)";
    blank.address = "192.168.1.50:5900";
    [self loadProfileIntoEditor:&blank];
    _lblStatus.stringValue = @"Enter host:5900 and optional VNC password, then click Connect VNC.";
}

- (void)onSaveProfile:(id)sender
{
    (void)sender;
    const std::string addr = omg::trim(fromNS(_editAddr.stringValue));
    if (addr.empty()) {
        _lblStatus.stringValue = @"Please enter a server address first.";
        return;
    }
    omg::ServerProfile p;
    p.id = _selectedProfileId.empty() ? generateId() : _selectedProfileId;
    p.kind = _editingKind;
    p.name = omg::trim(fromNS(_editName.stringValue));
    if (p.name.empty()) p.name = addr;
    p.address = addr;
    p.username = omg::trim(fromNS(_editUser.stringValue));
    p.password = fromNS(_editPass.stringValue);
    p.rememberPassword = (_chkRemember.state == NSControlStateValueOn);
    _config.upsertProfile(p);
    _selectedProfileId = p.id;
    _config.save(_config.activePath());
    [_profileTable reloadData];
    _lblStatus.stringValue = toNS("Saved profile '" + p.name + "' to portable config.");
}

- (void)onDeleteProfile:(id)sender
{
    (void)sender;
    if (_selectedProfileId.empty()) return;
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

    const omg::ServerProfile snap = *p;
    _lblStatus.stringValue = toNS("Connecting to " + snap.address + "...");
    _btnConnect.enabled = NO;

    std::thread([self, snap]() {
        std::string err;
        const std::string resolved = omg::resolveGuacServerUrl(_http, snap.address, err);
        omg::GuacAuthSession auth;
        std::vector<omg::GuacConnectionItem> conns;
        bool ok = false;
        if (resolved.empty()) {
            err = "Server probe failed: " + err;
        } else {
            const auto loginRes = omg::guacLogin(
                _http, resolved, {{"username", snap.username}, {"password", snap.password}});
            if (!loginRes.ok) {
                err = loginRes.errorMessage;
            } else {
                const auto treeRes = omg::guacFetchConnections(_http, loginRes.session);
                if (!treeRes.ok) {
                    err = treeRes.errorMessage;
                } else {
                    ok = true;
                    auth = loginRes.session;
                    conns = treeRes.items;
                }
            }
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            _btnConnect.enabled = YES;
            if (!ok) {
                _lblStatus.stringValue = toNS("Sign-in error: " + err);
                return;
            }
            _activeAuth = auth;
            _allConns = conns;
            [self applyConnectionFilter];
            _lblStatus.stringValue = toNS("Signed in as " + _activeAuth.username + " — double-click a connection to open.");
        });
    }).detach();
}

- (void)onFilterChanged:(id)sender
{
    (void)sender;
    [self applyConnectionFilter];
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
}

- (omg::SessionCallbacks)makeSessionCallbacks
{
    omg::SessionCallbacks cbs;
    cbs.onFrameReady = [self]() {
        dispatch_async(dispatch_get_main_queue(), ^{
            _metalView.needsDisplay = YES;
        });
    };
    cbs.onStateChanged = [self](omg::SessionState state, const std::string& msg) {
        dispatch_async(dispatch_get_main_queue(), ^{
            _lblStats.stringValue = toNS(msg);
            if (state == omg::SessionState::Error) {
                NSAlert* a = [[NSAlert alloc] init];
                a.messageText = @"Connection Error";
                a.informativeText = toNS(msg);
                [a runModal];
                [self onBackToServers:nil];
                _lblStatus.stringValue = toNS("Error: " + msg);
            }
        });
    };
    cbs.onClipboard = [self](const std::string& text) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!_config.prefs().syncClipboard) return;
            _lastRemoteClip = text;
            NSPasteboard* pb = [NSPasteboard generalPasteboard];
            [pb clearContents];
            [pb setString:toNS(text) forType:NSPasteboardTypeString];
            _lastPasteboardCount = pb.changeCount;
        });
    };
    cbs.onDesktopName = [self](const std::string& name) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!name.empty()) _window.title = toNS("OMG Desktop — " + name);
        });
    };
    return cbs;
}

- (void)onLaunchGuacConnection:(id)sender
{
    (void)sender;
    const NSInteger row = _connTable.selectedRow;
    if (row < 0 || static_cast<size_t>(row) >= _filteredConns.size()) return;

    _lastSessionKind = omg::ProfileKind::Guacamole;
    _lastGuacConn = _filteredConns[static_cast<size_t>(row)];
    [self enterSessionViewWithTitle:_lastGuacConn.name];

    const int cw = std::max(640, static_cast<int>(_metalView.bounds.size.width));
    const int ch = std::max(480, static_cast<int>(_metalView.bounds.size.height));
    auto guac = std::make_unique<omg::GuacSession>(_http, [self makeSessionCallbacks]);
    guac->connect(
        _activeAuth.baseUrl, _activeAuth.authToken, _lastGuacConn.id, _lastGuacConn.dataSource,
        cw, ch, 144, _config.prefs().speedMode);
    _session = std::move(guac);
    _metalView.session = _session.get();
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
    _window.contentView = _sessionView;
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
        const int cw = std::max(640, static_cast<int>(_metalView.bounds.size.width));
        const int ch = std::max(480, static_cast<int>(_metalView.bounds.size.height));
        auto guac = std::make_unique<omg::GuacSession>(_http, [self makeSessionCallbacks]);
        guac->connect(
            _activeAuth.baseUrl, _activeAuth.authToken, _lastGuacConn.id, _lastGuacConn.dataSource,
            cw, ch, 144, _config.prefs().speedMode);
        _session = std::move(guac);
        _metalView.session = _session.get();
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
                if (text != _lastRemoteClip) {
                    _lastRemoteClip.clear();
                    _session->sendClipboard(text);
                }
            }
        }
    }
}

// NSTableViewDataSource / Delegate
- (NSInteger)numberOfRowsInTableView:(NSTableView*)tv
{
    if (tv == _profileTable) return static_cast<NSInteger>(_config.profiles().size());
    return static_cast<NSInteger>(_filteredConns.size());
}

- (NSView*)tableView:(NSTableView*)tv viewForTableColumn:(NSTableColumn*)col row:(NSInteger)row
{
    (void)col;
    NSTextField* cell = [tv makeViewWithIdentifier:@"cell" owner:self];
    if (!cell) {
        cell = [NSTextField labelWithString:@""];
        cell.identifier = @"cell";
        cell.lineBreakMode = NSLineBreakByTruncatingTail;
    }
    if (tv == _profileTable) {
        const auto& p = _config.profiles()[static_cast<size_t>(row)];
        const std::string tag = (p.kind == omg::ProfileKind::DirectVnc) ? "[VNC]  " : "[Guac] ";
        cell.stringValue = toNS(tag + (p.name.empty() ? p.address : p.name));
    } else {
        const auto& c = _filteredConns[static_cast<size_t>(row)];
        std::string proto = c.protocol;
        for (char& ch : proto) {
            if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        }
        cell.stringValue = toNS("[" + proto + "]  " + c.name);
    }
    return cell;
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
