#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#import "macos/MetalView.h"

#include "core/ConfigStore.h"
#include "core/CredentialPrompt.h"
#include "core/Crypto.h"
#include "core/DiagnosticLog.h"
#include "core/GuacStatus.h"
#include "core/Keysyms.h"
#include "core/SecureString.h"
#include "core/Utf8.h"
#include "net/GuacApi.h"
#include "net/GuacSession.h"
#include "net/HttpClient.h"
#include "net/RfbClient.h"

#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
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
    return "srv-" + omg::csprngHex(8);
}

int64_t steadyNowMs() noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool isHttpUrl(std::string_view url) noexcept
{
    return url.size() >= 7
        && (url[0] == 'h' || url[0] == 'H')
        && (url[1] == 't' || url[1] == 'T')
        && (url[2] == 't' || url[2] == 'T')
        && (url[3] == 'p' || url[3] == 'P')
        && url[4] == ':' && url[5] == '/' && url[6] == '/';
}

std::string stripTrailingNewlines(std::string s)
{
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) {
        s.pop_back();
    }
    return s;
}

std::string formatLogTime(int64_t ms)
{
    const std::time_t secs = static_cast<std::time_t>(ms / 1000);
    const int remMs = static_cast<int>(std::abs(ms % 1000));
    std::tm tmBuf{};
    localtime_r(&secs, &tmBuf);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d",
                  tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec, remMs);
    return buf;
}

const char* logLevelLabel(omg::LogLevel lvl) noexcept
{
    switch (lvl) {
    case omg::LogLevel::Warn: return "WARN ";
    case omg::LogLevel::Error: return "ERROR";
    default: return "INFO ";
    }
}

NSColor* omgColor(double r, double g, double b, double a = 1.0)
{
    return [NSColor colorWithSRGBRed:r / 255.0 green:g / 255.0 blue:b / 255.0 alpha:a];
}

// Exact OpenMobileGuac flagship dark palette
NSColor* kBgWindow() { return omgColor(18, 21, 27); }      // #12151B
NSColor* kBgLog() { return omgColor(14, 17, 22); }         // #0E1116
NSColor* kBgCard() { return omgColor(26, 31, 40); }        // #1A1F28
NSColor* kBgSurface2() { return omgColor(37, 44, 56); }    // #252C38
NSColor* kBorderColor() { return omgColor(52, 61, 77); }   // #343D4D
NSColor* kAccentColor() { return omgColor(92, 200, 168); } // #5CC8A8
NSColor* kAccentSoft() { return omgColor(20, 54, 48); }    // #143630
NSColor* kSkySoft() { return omgColor(18, 48, 68); }       // #123044
NSColor* kSkyText() { return omgColor(100, 200, 255); }    // #64C8FF
NSColor* kAmberSoft() { return omgColor(62, 44, 18); }     // #3E2C12
NSColor* kAmberText() { return omgColor(251, 191, 36); }   // #FBBF24
NSColor* kDangerBg() { return omgColor(52, 24, 29); }      // #34181D
NSColor* kDangerBorder() { return omgColor(153, 44, 52); } // #992C34
NSColor* kDangerText() { return omgColor(248, 113, 113); } // #F87171
NSColor* kTextPrimary() { return omgColor(240, 243, 248); }// #F0F3F8
NSColor* kTextMuted() { return omgColor(168, 178, 196); }  // #A8B2C4

NSView* makeCardView(CGFloat radius = 10.0)
{
    NSView* v = [[NSView alloc] initWithFrame:NSZeroRect];
    v.translatesAutoresizingMaskIntoConstraints = NO;
    v.wantsLayer = YES;
    v.layer.backgroundColor = kBgCard().CGColor;
    v.layer.borderColor = kBorderColor().CGColor;
    v.layer.borderWidth = 1.0;
    v.layer.cornerRadius = radius;
    return v;
}

NSTextField* makePillBadge(NSString* title, NSColor* bg, NSColor* fg)
{
    NSTextField* lbl = [NSTextField labelWithString:title];
    lbl.translatesAutoresizingMaskIntoConstraints = NO;
    lbl.font = [NSFont boldSystemFontOfSize:10];
    lbl.textColor = fg;
    lbl.alignment = NSTextAlignmentCenter;
    lbl.wantsLayer = YES;
    lbl.layer.backgroundColor = bg.CGColor;
    lbl.layer.borderColor = fg.CGColor;
    lbl.layer.borderWidth = 1.0;
    lbl.layer.cornerRadius = 5.0;
    return lbl;
}

} // namespace

// Table view that fires doubleAction when Return/Enter is pressed (avoids keyEquivalent collision!)
@interface OmgActionTableView : NSTableView
@end

@implementation OmgActionTableView
- (void)keyDown:(NSEvent*)event
{
    if (event.keyCode == 36 || event.keyCode == 76) {
        if (self.target && self.doubleAction && self.selectedRow >= 0) {
            [NSApp sendAction:self.doubleAction to:self.target from:self];
            return;
        }
    }
    [super keyDown:event];
}
@end

// Helper object representing one dynamic field inside the dark credential sheet
@interface OmgCredFieldEntry : NSObject
@property (nonatomic, copy) NSString* paramName;
@property (nonatomic, assign) BOOL isSecret;
@property (nonatomic, assign) BOOL isMultiline;
@property (nonatomic, assign) BOOL isRevealed;
@property (nonatomic, strong) NSTextField* plainField;
@property (nonatomic, strong) NSSecureTextField* secureField;
@property (nonatomic, strong) NSTextView* textView;
@property (nonatomic, strong) NSButton* toggleButton;
- (NSString*)currentValue;
- (void)wipeControl;
@end

@implementation OmgCredFieldEntry
- (void)onToggleReveal:(id)sender
{
    (void)sender;
    if (!self.isSecret || self.isMultiline || !self.secureField || !self.plainField) return;
    if (self.isRevealed) {
        self.secureField.stringValue = self.plainField.stringValue ?: @"";
        self.plainField.stringValue = @"";
        self.plainField.hidden = YES;
        self.secureField.hidden = NO;
        self.isRevealed = NO;
        self.toggleButton.title = @"Show";
        [self.secureField.window makeFirstResponder:self.secureField];
    } else {
        self.plainField.stringValue = self.secureField.stringValue ?: @"";
        self.secureField.stringValue = @"";
        self.secureField.hidden = YES;
        self.plainField.hidden = NO;
        self.isRevealed = YES;
        self.toggleButton.title = @"Hide";
        [self.plainField.window makeFirstResponder:self.plainField];
    }
}

- (NSString*)currentValue
{
    if (self.isMultiline && self.textView) {
        return self.textView.string ?: @"";
    }
    if (self.isSecret && !self.isRevealed && self.secureField) {
        return self.secureField.stringValue ?: @"";
    }
    if (self.plainField) {
        return self.plainField.stringValue ?: @"";
    }
    return @"";
}

- (void)wipeControl
{
    if (self.secureField) self.secureField.stringValue = @"";
    if (self.plainField) self.plainField.stringValue = @"";
    if (self.textView) self.textView.string = @"";
}
@end

// Self-contained controller for dark window-attached credential sheets
@interface OmgCredSheetController : NSObject
@property (nonatomic, strong) NSWindow* sheetWindow;
@property (nonatomic, strong) NSMutableArray<OmgCredFieldEntry*>* entries;
@property (nonatomic, strong) NSButton* rememberCheckbox;
@property (nonatomic, assign) NSWindow* hostWindow;
- (void)onSubmit:(id)sender;
- (void)onCancel:(id)sender;
@end

@implementation OmgCredSheetController
- (void)onSubmit:(id)sender
{
    (void)sender;
    if (self.hostWindow && self.sheetWindow) {
        [self.hostWindow endSheet:self.sheetWindow returnCode:NSModalResponseOK];
    }
}

- (void)onCancel:(id)sender
{
    (void)sender;
    if (self.hostWindow && self.sheetWindow) {
        [self.hostWindow endSheet:self.sheetWindow returnCode:NSModalResponseCancel];
    }
}
@end

@interface OmgAppDelegate : NSObject <NSApplicationDelegate, NSTableViewDataSource, NSTableViewDelegate, NSWindowDelegate, NSTextFieldDelegate>
@end

@implementation OmgAppDelegate {
    NSWindow* _window;
    NSView* _launcherView;
    NSView* _sessionView;
    OmgMetalView* _metalView;

    // Launcher controls
    OmgActionTableView* _profileTable;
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
    OmgActionTableView* _connTable;
    NSTextField* _lblConnsEmpty;
    NSButton* _btnOpenConn;
    NSTextField* _lblStatus;

    // Session toolbar
    NSButton* _btnSpeed;
    NSButton* _btnCas;
    NSButton* _btnSwapCmd;
    NSButton* _btnScale;
    NSButton* _btnLog;
    NSTextField* _pillUnencrypted;
    NSTextField* _lblStats;

    // In-session dark status / error overlay (stacked above _metalView)
    NSView* _statusOverlayView;
    NSProgressIndicator* _overlaySpinner;
    NSTextField* _overlayBadge;
    NSTextField* _overlayHeading;
    NSTextField* _overlayDetail;
    NSTextField* _overlaySubBadge;
    NSButton* _btnOverlayRetry;
    NSButton* _btnOverlayLog;
    NSButton* _btnOverlayCancel;
    NSButton* _btnOverlayBack;

    // Dark NSPanel Diagnostics & Session Info
    NSPanel* _diagPanel;
    NSTextField* _diagKpiLine1;
    NSTextField* _diagKpiLine2;
    NSTextField* _diagKpiLine3;
    NSTextView* _diagTextView;
    NSButton* _diagChkHideHosts;
    NSButton* _diagBtnCopy;
    BOOL _diagHideHosts;
    size_t _diagLastCount;
    int64_t _diagLastTs;

    // Active credential sheet controller (retained while sheet is visible)
    OmgCredSheetController* _activeSheetCtrl;

    omg::ConfigStore _config;
    omg::HttpClient _http;
    std::string _selectedProfileId;
    omg::ProfileKind _editingKind;
    omg::GuacAuthSession _activeAuth;
    std::vector<omg::GuacConnectionItem> _allConns;
    std::vector<omg::GuacConnectionItem> _filteredConns;

    // Session & generation-guarded state machine
    std::unique_ptr<omg::IRemoteSession> _session;
    uint64_t _sessionGen;
    std::atomic<uint64_t> _activeSessionGen;
    omg::SessionState _sessionState;
    std::string _sessionHeading;
    std::string _sessionDetail;
    BOOL _sessionHasFirstFrame;
    int64_t _sessionConnectStartMs;
    BOOL _sessionIsAuthError;
    BOOL _sessionIsTokenExpired;
    BOOL _sessionIsRetryable;
    BOOL _sessionUnencrypted;
    std::string _sessionTitle;

    // Runtime `required` credential guard & staged persistence
    omg::RequiredAnswerGuard _requiredGuard;
    BOOL _hasPendingRememberParams;
    std::string _pendingRememberProfileId;
    std::string _pendingRememberConnId;
    std::map<std::string, std::string> _pendingRememberParams;
    std::string _lastRequiredError;

    omg::ProfileKind _lastSessionKind;
    omg::GuacConnectionItem _lastGuacConn;
    omg::ServerProfile _lastVncProfile;

    std::thread _authThread;
    BOOL _authInProgress;
    std::atomic<bool> _shuttingDown;
    std::mutex _tlsOrderMu;
    std::mutex _tlsMu;
    std::condition_variable _tlsCv;
    bool _tlsAbort;
    bool _tlsRequestActive;
    bool _tlsDone;
    bool _tlsAccepted;
    uint64_t _tlsPromptSeq;

    NSTimer* _uiTimer;
    NSInteger _lastPasteboardCount;
    std::string _lastRemoteClip;
}

- (void)clearStagedRememberParams
{
    for (auto& kv : _pendingRememberParams) {
        omg::secureWipeString(kv.second);
    }
    _pendingRememberParams.clear();
    _pendingRememberProfileId.clear();
    _pendingRememberConnId.clear();
    _hasPendingRememberParams = NO;
}

- (void)setupMainMenu
{
    NSMenu* mainMenu = [[NSMenu alloc] init];

    NSMenuItem* appItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:appItem];
    NSMenu* appMenu = [[NSMenu alloc] initWithTitle:@"OpenMobileGuac Desktop"];
    [appMenu addItemWithTitle:@"Diagnostics & Session Log" action:@selector(onOpenDiagnostics:) keyEquivalent:@"l"];
    [appMenu addItem:[NSMenuItem separatorItem]];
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
    _authInProgress = NO;
    _tlsAbort = false;
    _tlsRequestActive = false;
    _tlsDone = false;
    _tlsAccepted = false;
    _tlsPromptSeq = 0;
    _sessionGen = 0;
    _activeSessionGen.store(0);
    _sessionState = omg::SessionState::Disconnected;
    _diagHideHosts = YES;
    _diagLastCount = 0;
    _diagLastTs = 0;

    [self setupMainMenu];

    _config.loadVault();
    _http.setConfigStore(&_config);
    omg::diagLog().info("app", "OMG Desktop v" + std::string(OMG_DESKTOP_VERSION) + " initialized (" + _config.storageLabel() + ")");

    __weak OmgAppDelegate* weakSelf = self;
    _http.setTlsTrustPrompt([weakSelf](const std::string& hostKey, const std::string& fp, bool isMismatch) -> bool {
        __strong OmgAppDelegate* strongSelf = weakSelf;
        if (!strongSelf || strongSelf->_shuttingDown.load()) return false;

        std::lock_guard<std::mutex> orderLock(strongSelf->_tlsOrderMu);
        if (strongSelf->_shuttingDown.load()) return false;

        std::unique_lock<std::mutex> lock(strongSelf->_tlsMu);
        if (strongSelf->_tlsAbort || strongSelf->_shuttingDown.load()) return false;
        const uint64_t seq = ++strongSelf->_tlsPromptSeq;
        strongSelf->_tlsRequestActive = true;
        strongSelf->_tlsDone = false;
        strongSelf->_tlsAccepted = false;

        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* s = weakSelf;
            if (!s) return;
            bool shouldPrompt = false;
            {
                std::lock_guard<std::mutex> lk(s->_tlsMu);
                shouldPrompt = (!s->_shuttingDown.load() && !s->_tlsAbort
                                && s->_tlsRequestActive && !s->_tlsDone
                                && s->_tlsPromptSeq == seq);
            }
            if (!shouldPrompt) return;

            NSAlert* alert = [[NSAlert alloc] init];
            alert.alertStyle = isMismatch ? NSAlertStyleCritical : NSAlertStyleWarning;
            alert.messageText = isMismatch ? @"TLS Certificate Mismatch!" : @"Trust Server Certificate?";
            alert.informativeText = [NSString stringWithFormat:
                @"%@\n\nHost: %s\nSHA-256:\n%s\n\nTrust and pin this certificate in your encrypted OS vault?",
                isMismatch
                    ? @"WARNING: The server certificate has changed since it was last pinned."
                    : @"The server presented a self-signed or untrusted TLS certificate.",
                hostKey.c_str(), fp.c_str()];
            [alert addButtonWithTitle:@"Cancel"];
            [alert addButtonWithTitle:@"Trust & Pin"];
            const bool ok = ([alert runModal] == NSAlertSecondButtonReturn);

            {
                std::lock_guard<std::mutex> lk(s->_tlsMu);
                if (s->_tlsPromptSeq == seq) {
                    s->_tlsAccepted = ok;
                    s->_tlsDone = true;
                    s->_tlsRequestActive = false;
                }
            }
            s->_tlsCv.notify_all();
        });

        strongSelf->_tlsCv.wait(lock, [&] {
            return strongSelf->_tlsDone || strongSelf->_tlsAbort || strongSelf->_shuttingDown.load();
        });
        const bool accepted = strongSelf->_tlsAccepted && !strongSelf->_tlsAbort && !strongSelf->_shuttingDown.load();
        strongSelf->_tlsRequestActive = false;
        return accepted;
    });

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
        _tlsAbort = true;
        ++_tlsPromptSeq;
        _tlsRequestActive = false;
        _tlsDone = true;
        _tlsAccepted = false;
    }
    _tlsCv.notify_all();

    [_uiTimer invalidate];
    _uiTimer = nil;

    [self stopActiveSession];
    if (_authThread.joinable()) {
        _authThread.join();
    }

    // Best-effort Guacamole logout and secret wiping on terminate
    if (!_activeAuth.authToken.empty() && !_activeAuth.baseUrl.empty()) {
        omg::guacLogout(_http, _activeAuth);
    }
    omg::secureWipeString(_activeAuth.authToken);
    omg::secureWipeString(_lastVncProfile.password);
    [self clearStagedRememberParams];
    if (_editPass) _editPass.stringValue = @"";

    _config.prefs().windowWidth = static_cast<int>(_window.frame.size.width);
    _config.prefs().windowHeight = static_cast<int>(_window.frame.size.height);
    _config.saveVault();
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
    NSTextField* brandSub = [self makeLabel:[NSString stringWithFormat:@"Desktop v%s", OMG_DESKTOP_VERSION] size:11 bold:NO muted:YES];

    NSScrollView* pScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    pScroll.translatesAutoresizingMaskIntoConstraints = NO;
    pScroll.hasVerticalScroller = YES;
    pScroll.drawsBackground = NO;
    pScroll.borderType = NSNoBorder;

    _profileTable = [[OmgActionTableView alloc] initWithFrame:NSZeroRect];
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

    _chkRemember = [NSButton checkboxWithTitle:@"Remember password (encrypted vault)" target:nil action:nil];
    _chkRemember.translatesAutoresizingMaskIntoConstraints = NO;
    _chkRemember.state = NSControlStateValueOn;

    NSButton* btnSave = [self makeButton:@"Save" action:@selector(onSaveProfile:) primary:NO];
    // NOTE: Intentionally no keyEquivalent = @"\r" on _btnConnect so pressing Return in _connTable launches connection!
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
    _editFilter.delegate = self;

    _connScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    _connScroll.translatesAutoresizingMaskIntoConstraints = NO;
    _connScroll.hasVerticalScroller = YES;
    _connScroll.drawsBackground = NO;
    _connScroll.borderType = NSNoBorder;

    _connTable = [[OmgActionTableView alloc] initWithFrame:NSZeroRect];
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

    _btnOpenConn = [self makeButton:@"Connect Selected" action:@selector(onLaunchGuacConnection:) primary:YES];
    _btnOpenConn.enabled = NO;

    NSTextField* lPort = [self makeLabel:toNS(_config.storageLabel()) size:11 bold:NO muted:YES];
    NSButton* btnLauncherLog = [self makeButton:@"View Log" action:@selector(onOpenDiagnostics:) primary:NO];

    [connsCard addSubview:_lblConnsHeader];
    [connsCard addSubview:_editFilter];
    [connsCard addSubview:_connScroll];
    [connsCard addSubview:_lblConnsEmpty];
    [connsCard addSubview:_btnOpenConn];
    [connsCard addSubview:lPort];
    [connsCard addSubview:btnLauncherLog];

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

        [btnLauncherLog.centerYAnchor constraintEqualToAnchor:_btnOpenConn.centerYAnchor],
        [btnLauncherLog.trailingAnchor constraintEqualToAnchor:connsCard.trailingAnchor constant:-16],

        [lPort.centerYAnchor constraintEqualToAnchor:_btnOpenConn.centerYAnchor],
        [lPort.trailingAnchor constraintEqualToAnchor:btnLauncherLog.leadingAnchor constant:-12],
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
    _btnLog = [self makeButton:@"Log" action:@selector(onOpenDiagnostics:) primary:NO];
    NSButton* bFs = [self makeButton:@"Fullscreen" action:@selector(onToggleFullscreen:) primary:NO];

    _btnSpeed.toolTip = @"Toggle Speed (low latency + Lossless Text Settle) vs Quality mode";
    _btnCas.toolTip = @"Cycle Metal AMD FidelityFX CAS sharpening (Crisp / Max / Off)";
    _btnSwapCmd.toolTip = @"Map macOS Command key to remote Ctrl for Windows/Linux shortcuts";
    _btnScale.toolTip = @"Toggle aspect-preserving Fit vs 1:1 native pixels";
    _btnLog.toolTip = @"Open live Diagnostics & Session Info log";

    _pillUnencrypted = makePillBadge(@"UNENCRYPTED", kAmberSoft(), kAmberText());
    _pillUnencrypted.hidden = YES;

    _lblStats = [self makeLabel:@"" size:11 bold:NO muted:YES];
    _lblStats.alignment = NSTextAlignmentRight;
    _lblStats.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
    _lblStats.toolTip = @"Click to open Diagnostics & Session Info";
    NSClickGestureRecognizer* statsClick = [[NSClickGestureRecognizer alloc] initWithTarget:self action:@selector(onOpenDiagnostics:)];
    [_lblStats addGestureRecognizer:statsClick];

    NSStackView* leftBtns = [NSStackView stackViewWithViews:@[bBack, bReconn, _btnSpeed, _btnCas, _btnSwapCmd, _btnScale, bCad, _btnLog, bFs]];
    leftBtns.translatesAutoresizingMaskIntoConstraints = NO;
    leftBtns.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    leftBtns.spacing = 5;

    [bar addSubview:leftBtns];
    [bar addSubview:_pillUnencrypted];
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

    // ---- In-Session Dark Status / Error Overlay ----
    _statusOverlayView = [[NSView alloc] initWithFrame:NSZeroRect];
    _statusOverlayView.translatesAutoresizingMaskIntoConstraints = NO;
    _statusOverlayView.wantsLayer = YES;
    _statusOverlayView.layer.backgroundColor = omgColor(18, 21, 27, 0.94).CGColor;

    NSView* ovCard = makeCardView(12.0);
    [_statusOverlayView addSubview:ovCard];

    _overlaySpinner = [[NSProgressIndicator alloc] initWithFrame:NSZeroRect];
    _overlaySpinner.translatesAutoresizingMaskIntoConstraints = NO;
    _overlaySpinner.style = NSProgressIndicatorStyleSpinning;
    _overlaySpinner.controlSize = NSControlSizeRegular;
    _overlaySpinner.displayedWhenStopped = NO;

    _overlayBadge = makePillBadge(@"CONNECTION ERROR", kDangerBg(), kDangerText());
    _overlayBadge.hidden = YES;

    _overlayHeading = [self makeLabel:@"Connecting..." size:15 bold:YES muted:NO];
    _overlayHeading.alignment = NSTextAlignmentCenter;

    _overlayDetail = [self makeLabel:@"" size:12 bold:NO muted:YES];
    _overlayDetail.alignment = NSTextAlignmentCenter;
    _overlayDetail.maximumNumberOfLines = 4;
    _overlayDetail.lineBreakMode = NSLineBreakByWordWrapping;

    _overlaySubBadge = makePillBadge(@"UNENCRYPTED CONNECTION", kAmberSoft(), kAmberText());
    _overlaySubBadge.hidden = YES;

    _btnOverlayRetry = [self makeButton:@"Retry" action:@selector(onOverlayRetry:) primary:YES];
    _btnOverlayLog = [self makeButton:@"View Log" action:@selector(onOpenDiagnostics:) primary:NO];
    _btnOverlayCancel = [self makeButton:@"Cancel" action:@selector(onOverlayCancel:) primary:NO];
    _btnOverlayBack = [self makeButton:@"← Servers" action:@selector(onBackToServers:) primary:NO];

    NSStackView* ovBtnStack = [NSStackView stackViewWithViews:@[_btnOverlayRetry, _btnOverlayLog, _btnOverlayCancel, _btnOverlayBack]];
    ovBtnStack.translatesAutoresizingMaskIntoConstraints = NO;
    ovBtnStack.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    ovBtnStack.spacing = 8;

    [ovCard addSubview:_overlaySpinner];
    [ovCard addSubview:_overlayBadge];
    [ovCard addSubview:_overlayHeading];
    [ovCard addSubview:_overlayDetail];
    [ovCard addSubview:_overlaySubBadge];
    [ovCard addSubview:ovBtnStack];

    [NSLayoutConstraint activateConstraints:@[
        [ovCard.centerXAnchor constraintEqualToAnchor:_statusOverlayView.centerXAnchor],
        [ovCard.centerYAnchor constraintEqualToAnchor:_statusOverlayView.centerYAnchor],
        [ovCard.widthAnchor constraintEqualToConstant:440],

        [_overlaySpinner.topAnchor constraintEqualToAnchor:ovCard.topAnchor constant:24],
        [_overlaySpinner.centerXAnchor constraintEqualToAnchor:ovCard.centerXAnchor],

        [_overlayBadge.topAnchor constraintEqualToAnchor:ovCard.topAnchor constant:24],
        [_overlayBadge.centerXAnchor constraintEqualToAnchor:ovCard.centerXAnchor],
        [_overlayBadge.widthAnchor constraintGreaterThanOrEqualToConstant:156],
        [_overlayBadge.heightAnchor constraintEqualToConstant:22],

        [_overlayHeading.topAnchor constraintEqualToAnchor:ovCard.topAnchor constant:62],
        [_overlayHeading.leadingAnchor constraintEqualToAnchor:ovCard.leadingAnchor constant:22],
        [_overlayHeading.trailingAnchor constraintEqualToAnchor:ovCard.trailingAnchor constant:-22],

        [_overlayDetail.topAnchor constraintEqualToAnchor:_overlayHeading.bottomAnchor constant:8],
        [_overlayDetail.leadingAnchor constraintEqualToAnchor:ovCard.leadingAnchor constant:22],
        [_overlayDetail.trailingAnchor constraintEqualToAnchor:ovCard.trailingAnchor constant:-22],

        [_overlaySubBadge.topAnchor constraintEqualToAnchor:_overlayDetail.bottomAnchor constant:12],
        [_overlaySubBadge.centerXAnchor constraintEqualToAnchor:ovCard.centerXAnchor],
        [_overlaySubBadge.widthAnchor constraintGreaterThanOrEqualToConstant:196],
        [_overlaySubBadge.heightAnchor constraintEqualToConstant:20],

        [ovBtnStack.topAnchor constraintEqualToAnchor:_overlaySubBadge.bottomAnchor constant:18],
        [ovBtnStack.centerXAnchor constraintEqualToAnchor:ovCard.centerXAnchor],
        [ovBtnStack.bottomAnchor constraintEqualToAnchor:ovCard.bottomAnchor constant:-22],
    ]];

    [_sessionView addSubview:bar];
    [_sessionView addSubview:_metalView];
    [_sessionView addSubview:_statusOverlayView];

    [NSLayoutConstraint activateConstraints:@[
        [bar.topAnchor constraintEqualToAnchor:_sessionView.topAnchor],
        [bar.leadingAnchor constraintEqualToAnchor:_sessionView.leadingAnchor],
        [bar.trailingAnchor constraintEqualToAnchor:_sessionView.trailingAnchor],
        [bar.heightAnchor constraintEqualToConstant:42],

        [leftBtns.leadingAnchor constraintEqualToAnchor:bar.leadingAnchor constant:10],
        [leftBtns.centerYAnchor constraintEqualToAnchor:bar.centerYAnchor],

        [_pillUnencrypted.leadingAnchor constraintEqualToAnchor:leftBtns.trailingAnchor constant:8],
        [_pillUnencrypted.centerYAnchor constraintEqualToAnchor:bar.centerYAnchor],
        [_pillUnencrypted.widthAnchor constraintEqualToConstant:92],
        [_pillUnencrypted.heightAnchor constraintEqualToConstant:20],

        [_lblStats.leadingAnchor constraintGreaterThanOrEqualToAnchor:_pillUnencrypted.trailingAnchor constant:8],
        [_lblStats.trailingAnchor constraintEqualToAnchor:bar.trailingAnchor constant:-12],
        [_lblStats.centerYAnchor constraintEqualToAnchor:bar.centerYAnchor],

        [_metalView.topAnchor constraintEqualToAnchor:bar.bottomAnchor],
        [_metalView.leadingAnchor constraintEqualToAnchor:_sessionView.leadingAnchor],
        [_metalView.trailingAnchor constraintEqualToAnchor:_sessionView.trailingAnchor],
        [_metalView.bottomAnchor constraintEqualToAnchor:_sessionView.bottomAnchor],

        [_statusOverlayView.topAnchor constraintEqualToAnchor:_metalView.topAnchor],
        [_statusOverlayView.leadingAnchor constraintEqualToAnchor:_metalView.leadingAnchor],
        [_statusOverlayView.trailingAnchor constraintEqualToAnchor:_metalView.trailingAnchor],
        [_statusOverlayView.bottomAnchor constraintEqualToAnchor:_metalView.bottomAnchor],
    ]];
}

// ============================================================================
// Dark NSPanel: Diagnostics & Session Info
// ============================================================================

- (void)ensureDiagnosticsPanel
{
    if (_diagPanel) return;

    _diagPanel = [[NSPanel alloc]
        initWithContentRect:NSMakeRect(0, 0, 580, 440)
                  styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                             | NSWindowStyleMaskResizable | NSWindowStyleMaskUtilityWindow)
                    backing:NSBackingStoreBuffered
                      defer:NO];
    _diagPanel.title = @"Diagnostics & Session Info";
    _diagPanel.minSize = NSMakeSize(460, 320);
    _diagPanel.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    _diagPanel.backgroundColor = kBgWindow();
    _diagPanel.floatingPanel = NO;
    _diagPanel.hidesOnDeactivate = NO;
    [_diagPanel center];

    NSView* root = _diagPanel.contentView;
    NSView* kpiCard = makeCardView(9.0);

    _diagKpiLine1 = [self makeLabel:@"State: Launcher (idle)" size:12 bold:YES muted:NO];
    _diagKpiLine2 = [self makeLabel:@"Resolution: —" size:11 bold:NO muted:NO];
    _diagKpiLine2.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
    _diagKpiLine2.textColor = kAccentColor();
    _diagKpiLine3 = [self makeLabel:toNS("Renderer: Metal (CAS)   |   Storage: " + _config.storageLabel()) size:10 bold:NO muted:YES];

    [kpiCard addSubview:_diagKpiLine1];
    [kpiCard addSubview:_diagKpiLine2];
    [kpiCard addSubview:_diagKpiLine3];

    NSScrollView* logScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    logScroll.translatesAutoresizingMaskIntoConstraints = NO;
    logScroll.hasVerticalScroller = YES;
    logScroll.hasHorizontalScroller = YES;
    logScroll.borderType = NSBezelBorder;
    logScroll.drawsBackground = YES;
    logScroll.backgroundColor = kBgLog();

    _diagTextView = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 540, 260)];
    _diagTextView.editable = NO;
    _diagTextView.selectable = YES;
    _diagTextView.backgroundColor = kBgLog();
    _diagTextView.textColor = kTextPrimary();
    _diagTextView.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
    _diagTextView.autoresizingMask = NSViewWidthSizable;
    logScroll.documentView = _diagTextView;

    _diagChkHideHosts = [NSButton checkboxWithTitle:@"Hide hostnames" target:self action:@selector(onDiagToggleHideHosts:)];
    _diagChkHideHosts.translatesAutoresizingMaskIntoConstraints = NO;
    _diagChkHideHosts.state = _diagHideHosts ? NSControlStateValueOn : NSControlStateValueOff;

    NSButton* btnClear = [self makeButton:@"Clear" action:@selector(onDiagClear:) primary:NO];
    _diagBtnCopy = [self makeButton:@"Copy Report" action:@selector(onDiagCopy:) primary:YES];

    [root addSubview:kpiCard];
    [root addSubview:logScroll];
    [root addSubview:_diagChkHideHosts];
    [root addSubview:btnClear];
    [root addSubview:_diagBtnCopy];

    [NSLayoutConstraint activateConstraints:@[
        [kpiCard.topAnchor constraintEqualToAnchor:root.topAnchor constant:14],
        [kpiCard.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:14],
        [kpiCard.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-14],

        [_diagKpiLine1.topAnchor constraintEqualToAnchor:kpiCard.topAnchor constant:10],
        [_diagKpiLine1.leadingAnchor constraintEqualToAnchor:kpiCard.leadingAnchor constant:12],
        [_diagKpiLine1.trailingAnchor constraintEqualToAnchor:kpiCard.trailingAnchor constant:-12],

        [_diagKpiLine2.topAnchor constraintEqualToAnchor:_diagKpiLine1.bottomAnchor constant:4],
        [_diagKpiLine2.leadingAnchor constraintEqualToAnchor:_diagKpiLine1.leadingAnchor],
        [_diagKpiLine2.trailingAnchor constraintEqualToAnchor:_diagKpiLine1.trailingAnchor],

        [_diagKpiLine3.topAnchor constraintEqualToAnchor:_diagKpiLine2.bottomAnchor constant:4],
        [_diagKpiLine3.leadingAnchor constraintEqualToAnchor:_diagKpiLine1.leadingAnchor],
        [_diagKpiLine3.trailingAnchor constraintEqualToAnchor:_diagKpiLine1.trailingAnchor],
        [_diagKpiLine3.bottomAnchor constraintEqualToAnchor:kpiCard.bottomAnchor constant:-10],

        [logScroll.topAnchor constraintEqualToAnchor:kpiCard.bottomAnchor constant:10],
        [logScroll.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:14],
        [logScroll.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-14],
        [logScroll.bottomAnchor constraintEqualToAnchor:_diagBtnCopy.topAnchor constant:-12],

        [_diagChkHideHosts.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:14],
        [_diagChkHideHosts.centerYAnchor constraintEqualToAnchor:_diagBtnCopy.centerYAnchor],

        [_diagBtnCopy.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-14],
        [_diagBtnCopy.bottomAnchor constraintEqualToAnchor:root.bottomAnchor constant:-14],

        [btnClear.trailingAnchor constraintEqualToAnchor:_diagBtnCopy.leadingAnchor constant:-8],
        [btnClear.centerYAnchor constraintEqualToAnchor:_diagBtnCopy.centerYAnchor],
    ]];
}

- (void)refreshDiagnosticsPanelForce:(BOOL)force
{
    if (!_diagPanel || !_diagPanel.isVisible) return;

    std::string stateStr = "Launcher (idle)";
    std::string codecStr = "—";
    std::string resStr = "—";
    std::string rttFpsStr = "—";
    std::string rxTxStr = "—";
    std::string encStr = "—";

    if (_window.contentView == _sessionView) {
        switch (_sessionState) {
        case omg::SessionState::Connecting: stateStr = "Connecting"; break;
        case omg::SessionState::Waiting: stateStr = "Waiting"; break;
        case omg::SessionState::Prompting: stateStr = "Prompting"; break;
        case omg::SessionState::Connected: stateStr = "Connected"; break;
        case omg::SessionState::Error: stateStr = "Error"; break;
        case omg::SessionState::Disconnected: stateStr = "Disconnected"; break;
        }
        encStr = _sessionUnencrypted ? "UNENCRYPTED" : "TLS Encrypted";
        if (_session) {
            const auto st = _session->stats();
            if (!st.codecLabel.empty()) codecStr = st.codecLabel;
            if (st.remoteWidth > 0 && st.remoteHeight > 0) {
                resStr = std::to_string(st.remoteWidth) + "x" + std::to_string(st.remoteHeight);
            }
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.0f ms · %.0f fps", st.rttMs, st.fps);
            rttFpsStr = buf;
            std::snprintf(buf, sizeof(buf), "RX %llu / TX %llu",
                          static_cast<unsigned long long>(st.rxInstructions),
                          static_cast<unsigned long long>(st.txInstructions));
            rxTxStr = buf;
        }
    }

    _diagKpiLine1.stringValue = toNS("State: " + stateStr + "   |   Protocol: " + codecStr + "   |   Security: " + encStr);
    _diagKpiLine2.stringValue = toNS("Resolution: " + resStr + "   |   Latency/FPS: " + rttFpsStr + "   |   " + rxTxStr);

    const auto entries = omg::diagLog().entries();
    const int64_t lastTs = entries.empty() ? 0 : entries.back().timestampMs;
    if (!force && entries.size() == _diagLastCount && lastTs == _diagLastTs) return;
    _diagLastCount = entries.size();
    _diagLastTs = lastTs;

    std::string text;
    text.reserve(entries.size() * 96 + 64);
    if (entries.empty()) {
        text = "(No diagnostic events recorded yet.)\n";
    } else {
        for (const auto& e : entries) {
            const std::string msg = _diagHideHosts ? omg::DiagnosticLog::redactHostnames(e.message) : e.message;
            text += "[" + formatLogTime(e.timestampMs) + "] ";
            text += logLevelLabel(e.level);
            text += " [" + e.category + "] ";
            text += msg + "\n";
        }
    }

    _diagTextView.string = toNS(text);
    [_diagTextView scrollToEndOfDocument:nil];
}

- (void)onOpenDiagnostics:(id)sender
{
    (void)sender;
    [self ensureDiagnosticsPanel];
    [_diagPanel makeKeyAndOrderFront:nil];
    [self refreshDiagnosticsPanelForce:YES];
}

- (void)onDiagToggleHideHosts:(id)sender
{
    (void)sender;
    _diagHideHosts = (_diagChkHideHosts.state == NSControlStateValueOn);
    [self refreshDiagnosticsPanelForce:YES];
}

- (void)onDiagClear:(id)sender
{
    (void)sender;
    omg::diagLog().clear();
    [self refreshDiagnosticsPanelForce:YES];
}

- (void)onDiagCopy:(id)sender
{
    (void)sender;
    const std::string report = omg::diagLog().formatReport(_diagHideHosts ? true : false);
    NSPasteboard* pb = [NSPasteboard generalPasteboard];
    [pb clearContents];
    [pb setString:toNS(report) forType:NSPasteboardTypeString];
    _lastPasteboardCount = pb.changeCount;
    _diagBtnCopy.title = @"Copied!";
    __weak OmgAppDelegate* weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(1.8 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        __strong OmgAppDelegate* s = weakSelf;
        if (s && s->_diagBtnCopy) s->_diagBtnCopy.title = @"Copy Report";
    });
}

// ============================================================================
// Dark Window-Attached Sheet: Credentials (Guac `required` & MFA/TOTP)
// ============================================================================

- (void)presentCredentialSheetWithBadge:(NSString*)badgeText
                                heading:(NSString*)headingText
                               subtitle:(NSString*)subtitleText
                            errorBanner:(NSString*)errorText
                           primaryLabel:(NSString*)primaryLabel
                                  specs:(const std::vector<omg::CredentialFieldSpec>&)specs
                           showRemember:(BOOL)showRemember
                             completion:(void (^)(BOOL accepted, BOOL remember, std::vector<std::pair<std::string, std::string>> values))completion
{
    NSWindow* sheet = [[NSWindow alloc]
        initWithContentRect:NSMakeRect(0, 0, 440, 260)
                  styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable)
                    backing:NSBackingStoreBuffered
                      defer:NO];
    sheet.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    sheet.backgroundColor = kBgWindow();

    OmgCredSheetController* ctrl = [[OmgCredSheetController alloc] init];
    ctrl.sheetWindow = sheet;
    ctrl.hostWindow = _window;
    ctrl.entries = [NSMutableArray array];
    _activeSheetCtrl = ctrl;

    NSView* card = makeCardView(10.0);
    [sheet.contentView addSubview:card];

    NSStackView* stack = [[NSStackView alloc] initWithFrame:NSZeroRect];
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 10;

    NSTextField* badge = makePillBadge(badgeText, kAccentSoft(), kAccentColor());
    [badge.widthAnchor constraintGreaterThanOrEqualToConstant:136].active = YES;
    [badge.heightAnchor constraintEqualToConstant:20].active = YES;
    [stack addArrangedSubview:badge];

    NSTextField* titleLbl = [self makeLabel:headingText size:15 bold:YES muted:NO];
    [stack addArrangedSubview:titleLbl];

    NSTextField* subLbl = [self makeLabel:subtitleText size:12 bold:NO muted:YES];
    subLbl.maximumNumberOfLines = 3;
    subLbl.lineBreakMode = NSLineBreakByWordWrapping;
    [stack addArrangedSubview:subLbl];

    if (errorText && errorText.length > 0) {
        NSView* errBox = [[NSView alloc] initWithFrame:NSZeroRect];
        errBox.translatesAutoresizingMaskIntoConstraints = NO;
        errBox.wantsLayer = YES;
        errBox.layer.backgroundColor = kDangerBg().CGColor;
        errBox.layer.borderColor = kDangerBorder().CGColor;
        errBox.layer.borderWidth = 1.0;
        errBox.layer.cornerRadius = 7.0;

        NSTextField* errLbl = [self makeLabel:errorText size:11 bold:NO muted:NO];
        errLbl.textColor = kDangerText();
        errLbl.maximumNumberOfLines = 3;
        errLbl.lineBreakMode = NSLineBreakByWordWrapping;
        [errBox addSubview:errLbl];
        [NSLayoutConstraint activateConstraints:@[
            [errLbl.topAnchor constraintEqualToAnchor:errBox.topAnchor constant:8],
            [errLbl.bottomAnchor constraintEqualToAnchor:errBox.bottomAnchor constant:-8],
            [errLbl.leadingAnchor constraintEqualToAnchor:errBox.leadingAnchor constant:10],
            [errLbl.trailingAnchor constraintEqualToAnchor:errBox.trailingAnchor constant:-10],
        ]];
        [stack addArrangedSubview:errBox];
        [errBox.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;
    }

    NSView* firstInput = nil;
    for (const auto& sp : specs) {
        OmgCredFieldEntry* entry = [[OmgCredFieldEntry alloc] init];
        entry.paramName = toNS(sp.name);
        entry.isSecret = sp.secret ? YES : NO;
        entry.isMultiline = sp.multiline ? YES : NO;
        entry.isRevealed = NO;

        std::string up = sp.label;
        for (char& ch : up) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        NSTextField* flbl = [self makeLabel:toNS(up) size:10 bold:YES muted:YES];
        [stack addArrangedSubview:flbl];

        if (sp.multiline) {
            NSScrollView* sv = [[NSScrollView alloc] initWithFrame:NSZeroRect];
            sv.translatesAutoresizingMaskIntoConstraints = NO;
            sv.hasVerticalScroller = YES;
            sv.borderType = NSBezelBorder;
            sv.backgroundColor = kBgSurface2();

            NSTextView* tv = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 360, 80)];
            tv.backgroundColor = kBgSurface2();
            tv.textColor = kTextPrimary();
            tv.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
            tv.automaticQuoteSubstitutionEnabled = NO;
            tv.automaticDashSubstitutionEnabled = NO;
            tv.automaticSpellingCorrectionEnabled = NO;
            sv.documentView = tv;
            entry.textView = tv;

            [stack addArrangedSubview:sv];
            [sv.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;
            [sv.heightAnchor constraintEqualToConstant:84].active = YES;
            if (!firstInput) firstInput = tv;
        } else if (sp.secret) {
            NSView* row = [[NSView alloc] initWithFrame:NSZeroRect];
            row.translatesAutoresizingMaskIntoConstraints = NO;

            NSSecureTextField* sec = [[NSSecureTextField alloc] initWithFrame:NSZeroRect];
            sec.translatesAutoresizingMaskIntoConstraints = NO;
            sec.target = ctrl;
            sec.action = @selector(onSubmit:);

            NSTextField* plain = [[NSTextField alloc] initWithFrame:NSZeroRect];
            plain.translatesAutoresizingMaskIntoConstraints = NO;
            plain.hidden = YES;
            plain.target = ctrl;
            plain.action = @selector(onSubmit:);

            NSButton* toggle = [NSButton buttonWithTitle:@"Show" target:entry action:@selector(onToggleReveal:)];
            toggle.translatesAutoresizingMaskIntoConstraints = NO;
            toggle.bezelStyle = NSBezelStyleRounded;

            entry.secureField = sec;
            entry.plainField = plain;
            entry.toggleButton = toggle;

            [row addSubview:sec];
            [row addSubview:plain];
            [row addSubview:toggle];
            [NSLayoutConstraint activateConstraints:@[
                [sec.leadingAnchor constraintEqualToAnchor:row.leadingAnchor],
                [sec.topAnchor constraintEqualToAnchor:row.topAnchor],
                [sec.bottomAnchor constraintEqualToAnchor:row.bottomAnchor],
                [sec.trailingAnchor constraintEqualToAnchor:toggle.leadingAnchor constant:-6],

                [plain.leadingAnchor constraintEqualToAnchor:sec.leadingAnchor],
                [plain.trailingAnchor constraintEqualToAnchor:sec.trailingAnchor],
                [plain.topAnchor constraintEqualToAnchor:sec.topAnchor],
                [plain.bottomAnchor constraintEqualToAnchor:sec.bottomAnchor],

                [toggle.trailingAnchor constraintEqualToAnchor:row.trailingAnchor],
                [toggle.centerYAnchor constraintEqualToAnchor:sec.centerYAnchor],
                [toggle.widthAnchor constraintEqualToConstant:58],
            ]];

            [stack addArrangedSubview:row];
            [row.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;
            if (!firstInput) firstInput = sec;
        } else {
            NSTextField* tf = [[NSTextField alloc] initWithFrame:NSZeroRect];
            tf.translatesAutoresizingMaskIntoConstraints = NO;
            tf.target = ctrl;
            tf.action = @selector(onSubmit:);
            entry.plainField = tf;
            [stack addArrangedSubview:tf];
            [tf.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;
            if (!firstInput) firstInput = tf;
        }

        if (!sp.hint.empty()) {
            NSTextField* hintLbl = [self makeLabel:toNS(sp.hint) size:10 bold:NO muted:YES];
            [stack addArrangedSubview:hintLbl];
        }
        [ctrl.entries addObject:entry];
    }

    if (showRemember) {
        NSButton* rem = [NSButton checkboxWithTitle:@"Remember for this connection" target:nil action:nil];
        rem.translatesAutoresizingMaskIntoConstraints = NO;
        rem.state = NSControlStateValueOff;
        ctrl.rememberCheckbox = rem;
        [stack addArrangedSubview:rem];
    }

    NSButton* btnCancel = [NSButton buttonWithTitle:@"Cancel" target:ctrl action:@selector(onCancel:)];
    btnCancel.translatesAutoresizingMaskIntoConstraints = NO;
    btnCancel.bezelStyle = NSBezelStyleRounded;
    btnCancel.keyEquivalent = @"\x1b";

    NSButton* btnOk = [NSButton buttonWithTitle:primaryLabel target:ctrl action:@selector(onSubmit:)];
    btnOk.translatesAutoresizingMaskIntoConstraints = NO;
    btnOk.bezelStyle = NSBezelStyleRounded;
    btnOk.bezelColor = kAccentColor();
    btnOk.keyEquivalent = @"\r";

    NSView* btnRow = [[NSView alloc] initWithFrame:NSZeroRect];
    btnRow.translatesAutoresizingMaskIntoConstraints = NO;
    [btnRow addSubview:btnCancel];
    [btnRow addSubview:btnOk];
    [NSLayoutConstraint activateConstraints:@[
        [btnOk.trailingAnchor constraintEqualToAnchor:btnRow.trailingAnchor],
        [btnOk.topAnchor constraintEqualToAnchor:btnRow.topAnchor constant:6],
        [btnOk.bottomAnchor constraintEqualToAnchor:btnRow.bottomAnchor],
        [btnOk.widthAnchor constraintGreaterThanOrEqualToConstant:104],

        [btnCancel.trailingAnchor constraintEqualToAnchor:btnOk.leadingAnchor constant:-8],
        [btnCancel.centerYAnchor constraintEqualToAnchor:btnOk.centerYAnchor],
        [btnCancel.widthAnchor constraintGreaterThanOrEqualToConstant:84],
    ]];
    [stack addArrangedSubview:btnRow];
    [btnRow.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    [card addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [card.topAnchor constraintEqualToAnchor:sheet.contentView.topAnchor constant:16],
        [card.bottomAnchor constraintEqualToAnchor:sheet.contentView.bottomAnchor constant:-16],
        [card.leadingAnchor constraintEqualToAnchor:sheet.contentView.leadingAnchor constant:16],
        [card.trailingAnchor constraintEqualToAnchor:sheet.contentView.trailingAnchor constant:-16],
        [card.widthAnchor constraintEqualToConstant:408],

        [stack.topAnchor constraintEqualToAnchor:card.topAnchor constant:18],
        [stack.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-18],
        [stack.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:18],
        [stack.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-18],
    ]];

    [sheet layoutIfNeeded];
    if (firstInput) {
        [sheet makeFirstResponder:firstInput];
    }

    __weak OmgAppDelegate* weakSelf = self;
    [_window beginSheet:sheet completionHandler:^(NSModalResponse returnCode) {
        __strong OmgAppDelegate* s = weakSelf;
        const BOOL accepted = (returnCode == NSModalResponseOK);
        const BOOL remember = (ctrl.rememberCheckbox && ctrl.rememberCheckbox.state == NSControlStateValueOn);
        std::vector<std::pair<std::string, std::string>> vals;
        if (accepted) {
            vals.reserve(ctrl.entries.count);
            for (OmgCredFieldEntry* e in ctrl.entries) {
                std::string v = fromNS([e currentValue]);
                if (!e.isMultiline) {
                    v = stripTrailingNewlines(std::move(v));
                }
                vals.emplace_back(fromNS(e.paramName), std::move(v));
            }
        }
        // Wipe every text control before releasing sheet
        for (OmgCredFieldEntry* e in ctrl.entries) {
            [e wipeControl];
        }
        if (s && s->_activeSheetCtrl == ctrl) {
            s->_activeSheetCtrl = nil;
        }
        if (completion) {
            completion(accepted, remember, std::move(vals));
        } else {
            for (auto& kv : vals) omg::secureWipeString(kv.second);
        }
    }];
}

// ============================================================================
// Launcher State & Actions
// ============================================================================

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
        _lblConnsEmpty.stringValue = @"Direct VNC connects straight over TCP (TCP_NODELAY) with Tight/ZRLE,\nLossless Text Settle, and Metal CAS sharpening.\n\nNote: Direct VNC is unencrypted TCP — use over Tailscale, WireGuard, or LAN.";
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
    _pillUnencrypted.hidden = !_sessionUnencrypted;
    _metalView.casLevel = p.casSharpness;
    _metalView.scaleFit = p.scaleFit;
    _metalView.swapCmdCtrl = p.macSwapCmdCtrl;
    _metalView.needsDisplay = YES;
}

- (void)updateSessionStatsText
{
    if (_window.contentView != _sessionView) return;
    std::string codec = (_lastSessionKind == omg::ProfileKind::DirectVnc) ? "VNC" : "Guac";
    omg::SessionStats st{};
    if (_session) {
        st = _session->stats();
        if (!st.codecLabel.empty()) codec = st.codecLabel;
        if (st.unencrypted) _sessionUnencrypted = YES;
    }
    _pillUnencrypted.hidden = !_sessionUnencrypted;

    if (_sessionState == omg::SessionState::Connected && _sessionHasFirstFrame && st.remoteWidth > 0 && st.remoteHeight > 0) {
        _lblStats.textColor = kTextMuted();
        _lblStats.stringValue = [NSString stringWithFormat:@"%s  |  %.0f ms · %.0f fps  |  %dx%d",
            codec.c_str(), st.rttMs, st.fps, st.remoteWidth, st.remoteHeight];
    } else {
        const char* phase = "Disconnected";
        switch (_sessionState) {
        case omg::SessionState::Connecting: phase = "Connecting..."; break;
        case omg::SessionState::Waiting: phase = "Waiting for display..."; break;
        case omg::SessionState::Prompting: phase = "Waiting for credentials..."; break;
        case omg::SessionState::Connected: phase = "Connected"; break;
        case omg::SessionState::Error: phase = "Error"; break;
        case omg::SessionState::Disconnected: phase = "Disconnected"; break;
        }
        _lblStats.textColor = (_sessionState == omg::SessionState::Error) ? kDangerText() : kTextMuted();
        _lblStats.stringValue = [NSString stringWithFormat:@"%s  |  %s", codec.c_str(), phase];
    }
}

- (void)updateStatusOverlay
{
    if (_window.contentView != _sessionView) {
        _statusOverlayView.hidden = YES;
        [_overlaySpinner stopAnimation:nil];
        return;
    }

    const BOOL showOverlay = (!_sessionHasFirstFrame || _sessionState != omg::SessionState::Connected);
    _statusOverlayView.hidden = !showOverlay;
    if (!showOverlay) {
        [_overlaySpinner stopAnimation:nil];
        return;
    }

    const BOOL waitingFirstFrame = (_sessionState == omg::SessionState::Connected && !_sessionHasFirstFrame);
    const BOOL spinning = (_sessionState == omg::SessionState::Connecting
                           || _sessionState == omg::SessionState::Waiting
                           || waitingFirstFrame);
    const BOOL busy = (spinning || _sessionState == omg::SessionState::Prompting);
    const int64_t elapsedMs = (_sessionConnectStartMs > 0)
        ? std::max<int64_t>(0, steadyNowMs() - _sessionConnectStartMs) : 0;
    const int elapsedSec = static_cast<int>(elapsedMs / 1000);
    const BOOL slowConnect = spinning && (elapsedMs >= 8000);

    if (spinning) {
        _overlayBadge.hidden = YES;
        [_overlaySpinner startAnimation:nil];
    } else {
        [_overlaySpinner stopAnimation:nil];
        _overlayBadge.hidden = NO;
        if (_sessionState == omg::SessionState::Prompting) {
            _overlayBadge.stringValue = @"AUTHENTICATION";
            _overlayBadge.textColor = kAccentColor();
            _overlayBadge.layer.backgroundColor = kAccentSoft().CGColor;
            _overlayBadge.layer.borderColor = kAccentColor().CGColor;
        } else if (_sessionState == omg::SessionState::Error) {
            _overlayBadge.stringValue = _sessionIsTokenExpired
                ? @"SIGN-IN EXPIRED"
                : (_sessionIsAuthError ? @"AUTHENTICATION FAILED" : @"CONNECTION ERROR");
            _overlayBadge.textColor = kDangerText();
            _overlayBadge.layer.backgroundColor = kDangerBg().CGColor;
            _overlayBadge.layer.borderColor = kDangerText().CGColor;
        } else {
            _overlayBadge.stringValue = @"DISCONNECTED";
            _overlayBadge.textColor = kTextMuted();
            _overlayBadge.layer.backgroundColor = kBgSurface2().CGColor;
            _overlayBadge.layer.borderColor = kBorderColor().CGColor;
        }
    }

    std::string heading = _sessionHeading;
    if (slowConnect) {
        heading = "Still connecting — waking the host?";
    } else if (waitingFirstFrame && (heading.empty() || heading == "Connected")) {
        heading = "Waiting for remote screen...";
    } else if (heading.empty()) {
        switch (_sessionState) {
        case omg::SessionState::Connecting: heading = "Connecting..."; break;
        case omg::SessionState::Waiting: heading = "Waiting for remote screen..."; break;
        case omg::SessionState::Prompting: heading = "Waiting for credentials..."; break;
        case omg::SessionState::Connected: heading = "Connected"; break;
        case omg::SessionState::Error: heading = "Connection failed"; break;
        case omg::SessionState::Disconnected: heading = "Disconnected"; break;
        }
    }
    _overlayHeading.stringValue = toNS(heading);
    _overlayHeading.textColor = slowConnect ? kAmberText() : kTextPrimary();

    std::string detail = _sessionDetail;
    if (spinning) {
        if (detail.empty()) {
            detail = (_sessionState == omg::SessionState::Connecting)
                ? ("Establishing connection to " + _sessionTitle)
                : "Negotiating display session...";
        }
        detail += "  (" + std::to_string(elapsedSec) + "s)";
    } else if (detail.empty()) {
        detail = (_sessionState == omg::SessionState::Prompting)
            ? "Complete the credential prompt to continue."
            : "The remote session is not active.";
    }
    _overlayDetail.stringValue = toNS(detail);

    if (slowConnect) {
        _overlaySubBadge.stringValue = @"TAKING LONGER THAN USUAL — CHECK VIEW LOG";
        _overlaySubBadge.hidden = NO;
    } else if (_sessionUnencrypted) {
        _overlaySubBadge.stringValue = @"UNENCRYPTED CONNECTION";
        _overlaySubBadge.hidden = NO;
    } else {
        _overlaySubBadge.hidden = YES;
    }

    _btnOverlayRetry.hidden = busy;
    _btnOverlayBack.hidden = busy;
    _btnOverlayCancel.hidden = !busy;
    _btnOverlayLog.hidden = NO;
    _btnOverlayRetry.title = _sessionIsTokenExpired ? @"Sign In Again" : @"Retry";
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
    omg::secureWipeString(p.password);
    _selectedProfileId = p.id;
    _config.saveVault();
    [_profileTable reloadData];
    [self updateEmptyStates];
    [self setStatus:("Saved server '" + p.name + "' to encrypted vault.") isError:NO];
}

- (void)onDeleteProfile:(id)sender
{
    (void)sender;
    if (_selectedProfileId.empty()) return;
    const omg::ServerProfile* p = _config.findProfile(_selectedProfileId);
    const std::string label = p ? p->name : _selectedProfileId;

    NSAlert* confirm = [[NSAlert alloc] init];
    confirm.alertStyle = NSAlertStyleWarning;
    confirm.messageText = @"Delete Saved Server?";
    confirm.informativeText = toNS("Remove '" + label + "' and its saved credentials from your encrypted OS vault?");
    [confirm addButtonWithTitle:@"Cancel"];
    [confirm addButtonWithTitle:@"Delete"];
    if ([confirm runModal] != NSAlertSecondButtonReturn) return;

    _config.removeProfile(_selectedProfileId);
    _config.saveVault();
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
                 allowHttpFallback:(BOOL)allowHttpFallback
{
    if (_authInProgress) return;
    omg::ServerProfile* p = _config.findProfile(_selectedProfileId);
    if (!p) return;

    if (_authThread.joinable()) {
        _authThread.join();
    }

    _authInProgress = YES;

    omg::GuacAuthSession prevAuth = std::move(_activeAuth);
    _activeAuth = {};

    omg::ServerProfile snap = *p;
    auto extraCopy = extraFields;
    const bool allowHttp = allowHttpFallback ? true : false;
    [self setStatus:("Signing in to " + snap.address + "...") isError:NO];
    _btnConnect.enabled = NO;

    __weak OmgAppDelegate* weakSelf = self;
    _authThread = std::thread([weakSelf, snap = std::move(snap), extraCopy = std::move(extraCopy), allowHttp, prevAuth = std::move(prevAuth)]() mutable {
        __strong OmgAppDelegate* s = weakSelf;
        if (!s || s->_shuttingDown.load()) {
            omg::secureWipeString(snap.password);
            omg::secureWipeString(prevAuth.authToken);
            for (auto& kv : extraCopy) omg::secureWipeString(kv.second);
            return;
        }

        if (!prevAuth.authToken.empty() && !prevAuth.baseUrl.empty()) {
            omg::guacLogout(s->_http, prevAuth);
            omg::secureWipeString(prevAuth.authToken);
        }

        const auto resolveRes = omg::resolveGuacServerUrlSecure(s->_http, snap.address, allowHttp);
        omg::GuacAuthSession auth;
        std::vector<omg::GuacConnectionItem> conns;
        bool ok = false;
        bool needsMfa = false;
        std::vector<omg::GuacMfaField> mfaFields;
        std::string err;

        if (resolveRes.baseUrl.empty()) {
            err = resolveRes.errorMessage.empty()
                ? "Could not reach Guacamole server."
                : ("Server probe failed: " + resolveRes.errorMessage);
        } else {
            std::vector<std::pair<std::string, std::string>> fields = {
                {"username", snap.username},
                {"password", snap.password},
            };
            for (const auto& kv : extraCopy) fields.push_back(kv);

            const auto loginRes = omg::guacLogin(s->_http, resolveRes.baseUrl, fields);
            for (auto& kv : fields) omg::secureWipeString(kv.second);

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

        omg::secureWipeString(snap.password);

        if (s->_shuttingDown.load()) {
            omg::secureWipeString(auth.authToken);
            for (auto& kv : extraCopy) omg::secureWipeString(kv.second);
            return;
        }

        const bool httpFallbackAvail = resolveRes.httpFallbackAvailable;
        const std::string httpCandidate = resolveRes.httpCandidateUrl;

        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* ms = weakSelf;
            if (!ms || ms->_shuttingDown.load()) return;
            if (ms->_authThread.joinable()) {
                ms->_authThread.join();
            }
            ms->_authInProgress = NO;
            ms->_btnConnect.enabled = YES;
            if (!ok) {
                if (httpFallbackAvail && !httpCandidate.empty()) {
                    NSAlert* alert = [[NSAlert alloc] init];
                    alert.alertStyle = NSAlertStyleWarning;
                    alert.messageText = @"Connect Over Unencrypted HTTP?";
                    alert.informativeText = toNS(
                        "HTTPS is not available for " + httpCandidate
                        + ".\n\nContinuing over http:// will send your Guacamole username, password, and remote session without TLS encryption. Only continue on a trusted private network (Tailscale, WireGuard, or LAN).");
                    [alert addButtonWithTitle:@"Cancel"];
                    [alert addButtonWithTitle:@"Connect over HTTP"];
                    if ([alert runModal] == NSAlertSecondButtonReturn) {
                        omg::diagLog().warn("auth", "User explicitly confirmed cleartext HTTP fallback for " + httpCandidate);
                        [ms startSignInWithExtraFields:extraCopy allowHttpFallback:YES];
                        return;
                    }
                    [ms setStatus:"Sign-in cancelled (HTTPS unavailable)." isError:YES];
                    return;
                }
                if (needsMfa && !mfaFields.empty()) {
                    std::vector<omg::CredentialFieldSpec> specs;
                    for (const auto& f : mfaFields) {
                        if (f.name == "username" || f.name == "password") continue;
                        omg::CredentialFieldSpec sp;
                        sp.name = f.name;
                        sp.label = omg::humanizeParamName(f.name);
                        sp.secret = (omg::toLowerAscii(f.type) == "password") || omg::isSecretParamName(f.name);
                        sp.multiline = false;
                        specs.push_back(std::move(sp));
                    }
                    if (!specs.empty()) {
                        [ms presentCredentialSheetWithBadge:@"TWO-FACTOR VERIFICATION"
                                                    heading:@"Additional verification required"
                                                   subtitle:@"Enter the verification code or factor requested by your Guacamole server."
                                                errorBanner:nil
                                               primaryLabel:@"Verify"
                                                      specs:specs
                                               showRemember:NO
                                                 completion:^(BOOL accepted, BOOL remember, std::vector<std::pair<std::string, std::string>> vals) {
                                                     (void)remember;
                                                     __strong OmgAppDelegate* inner = weakSelf;
                                                     if (!inner) {
                                                         for (auto& kv : vals) omg::secureWipeString(kv.second);
                                                         return;
                                                     }
                                                     if (accepted && !vals.empty()) {
                                                         [inner startSignInWithExtraFields:vals allowHttpFallback:(allowHttp ? YES : NO)];
                                                     } else {
                                                         [inner setStatus:"Verification cancelled." isError:YES];
                                                     }
                                                     for (auto& kv : vals) omg::secureWipeString(kv.second);
                                                 }];
                        return;
                    }
                }
                [ms setStatus:("Sign-in error: " + err) isError:YES];
                return;
            }
            omg::secureWipeString(ms->_activeAuth.authToken);
            ms->_activeAuth = auth;
            ms->_allConns = conns;
            [ms applyConnectionFilter];
            [ms setStatus:("Signed in as " + ms->_activeAuth.username + " — double-click a connection or press Return to open.") isError:NO];
        });
        for (auto& kv : extraCopy) omg::secureWipeString(kv.second);
    });
}

- (void)onSignInOrConnect:(id)sender
{
    if (_authInProgress) return;
    [self onSaveProfile:sender];
    omg::ServerProfile* p = _config.findProfile(_selectedProfileId);
    if (!p) return;

    if (p->kind == omg::ProfileKind::DirectVnc) {
        [self startDirectVnc:*p];
        return;
    }
    [self startSignInWithExtraFields:{} allowHttpFallback:NO];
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

// ============================================================================
// Session Lifecycle, Generation Guard, `required` Handling & Overlay
// ============================================================================

- (void)stopActiveSession
{
    ++_sessionGen;
    _activeSessionGen.store(_sessionGen, std::memory_order_release);
    [self clearStagedRememberParams];

    // Wake/abort any pending TLS trust prompt BEFORE disconnect() so readerThread_
    // cannot deadlock on _tlsCv.wait() while the main thread joins it.
    {
        std::lock_guard<std::mutex> lk(_tlsMu);
        _tlsAbort = true;
        ++_tlsPromptSeq;
        _tlsAccepted = false;
        _tlsDone = true;
        _tlsRequestActive = false;
    }
    _tlsCv.notify_all();

    // Cancel any in-flight WebSocket open BEFORE disconnect() so main thread NEVER stalls!
    _http.cancelPendingWebSockets();
    if (_session) {
        _session->disconnect();
        _session.reset();
    }

    {
        std::lock_guard<std::mutex> lk(_tlsMu);
        _tlsAbort = false;
    }

    if (_metalView) {
        _metalView.session = nullptr;
        [_metalView resetSessionState];
    }
}

- (void)resetSessionUiStateWithTitle:(const std::string&)title unencrypted:(BOOL)unencrypted
{
    _sessionState = omg::SessionState::Connecting;
    _sessionHeading = "Connecting...";
    _sessionDetail = "Opening connection to " + title + "...";
    _sessionHasFirstFrame = NO;
    _sessionConnectStartMs = steadyNowMs();
    _sessionIsAuthError = NO;
    _sessionIsTokenExpired = NO;
    _sessionIsRetryable = YES;
    _sessionUnencrypted = unencrypted;
    _sessionTitle = title;
    _requiredGuard.reset();
    [self clearStagedRememberParams];
}

- (omg::SessionCallbacks)makeSessionCallbacksForGen:(uint64_t)gen
{
    __weak OmgAppDelegate* weakSelf = self;
    omg::SessionCallbacks cbs;

    cbs.onFrameReady = [weakSelf, gen]() {
        __strong OmgAppDelegate* s = weakSelf;
        if (!s || s->_shuttingDown.load()) return;
        if (gen != s->_activeSessionGen.load(std::memory_order_acquire)) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* ms = weakSelf;
            if (!ms || ms->_shuttingDown.load() || gen != ms->_sessionGen || !ms->_session) return;
            if (!ms->_sessionHasFirstFrame) {
                const auto st = ms->_session->stats();
                const bool hasFb = (st.remoteWidth > 0 && st.remoteHeight > 0)
                    || (ms->_session->framebuffer().width() > 0 && ms->_session->framebuffer().height() > 0);
                if (hasFb) {
                    ms->_sessionHasFirstFrame = YES;
                    if (ms->_sessionState == omg::SessionState::Connecting
                        || ms->_sessionState == omg::SessionState::Waiting
                        || ms->_sessionState == omg::SessionState::Prompting) {
                        ms->_sessionState = omg::SessionState::Connected;
                        ms->_sessionHeading = "Connected";
                    }
                    ms->_lastRequiredError.clear();
                    // Persist remembered credentials ONLY after first frame arrives!
                    if (ms->_hasPendingRememberParams && !ms->_pendingRememberProfileId.empty() && !ms->_pendingRememberConnId.empty()) {
                        ms->_config.setRememberedParams(ms->_pendingRememberProfileId, ms->_pendingRememberConnId, ms->_pendingRememberParams);
                        ms->_config.saveVault();
                        omg::diagLog().info("auth", "Saved remembered connection credentials to encrypted vault");
                        [ms clearStagedRememberParams];
                    }
                    [ms updateStatusOverlay];
                    [ms updateSessionStatsText];
                    [ms->_window makeFirstResponder:ms->_metalView];
                }
            }
            ms->_metalView.needsDisplay = YES;
        });
    };

    cbs.onStateEvent = [weakSelf, gen](const omg::SessionStateEvent& ev) {
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* s = weakSelf;
            if (!s || s->_shuttingDown.load() || gen != s->_sessionGen) return;

            s->_sessionState = ev.state;
            s->_sessionHeading = ev.message;
            s->_sessionDetail = ev.detail;
            s->_sessionIsAuthError = ev.isAuthError ? YES : NO;
            s->_sessionIsTokenExpired = ev.isTokenExpired ? YES : NO;
            s->_sessionIsRetryable = ev.isRetryable ? YES : NO;

            if (ev.state == omg::SessionState::Error && ev.isAuthError) {
                [s clearStagedRememberParams];
                if (s->_lastSessionKind == omg::ProfileKind::Guacamole
                    && !s->_selectedProfileId.empty()
                    && !s->_lastGuacConn.id.empty()) {
                    s->_config.clearRememberedParams(s->_selectedProfileId, s->_lastGuacConn.id);
                    s->_config.saveVault();
                    omg::diagLog().warn("auth", "Cleared remembered credentials after remote authentication failure");
                }
                s->_lastRequiredError = !ev.detail.empty() ? ev.detail : ev.message;
            }

            [s updateSessionStatsText];
            [s updateStatusOverlay];
            [s refreshDiagnosticsPanelForce:NO];
        });
    };

    cbs.onRequired = [weakSelf, gen](const std::vector<std::string>& paramNames) {
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* s = weakSelf;
            if (!s || s->_shuttingDown.load() || gen != s->_sessionGen || !s->_session) return;
            if (paramNames.empty()) return;

            s->_sessionState = omg::SessionState::Prompting;
            s->_sessionHeading = "Waiting for credentials...";
            s->_sessionDetail = "The remote host requested authentication parameters.";
            [s updateSessionStatsText];
            [s updateStatusOverlay];

            // Check remembered params + RequiredAnswerGuard first
            if (!s->_selectedProfileId.empty() && !s->_lastGuacConn.id.empty()) {
                auto remembered = s->_config.getRememberedParams(s->_selectedProfileId, s->_lastGuacConn.id);
                bool allFound = !remembered.empty();
                for (const auto& name : paramNames) {
                    if (remembered.find(name) == remembered.end()) {
                        allFound = false;
                        break;
                    }
                }
                if (allFound && s->_requiredGuard.canAutoAnswer(paramNames)) {
                    std::vector<std::pair<std::string, std::string>> autoVals;
                    autoVals.reserve(paramNames.size());
                    for (const auto& name : paramNames) {
                        autoVals.emplace_back(name, remembered[name]);
                    }
                    for (auto& kv : remembered) omg::secureWipeString(kv.second);

                    omg::diagLog().info("auth", "Auto-submitting remembered credentials for connection");
                    s->_sessionState = omg::SessionState::Waiting;
                    s->_sessionHeading = "Authenticating...";
                    s->_sessionDetail = "Submitting remembered credentials to remote host...";
                    [s updateSessionStatsText];
                    [s updateStatusOverlay];
                    s->_session->submitRequiredParams(autoVals);
                    for (auto& kv : autoVals) omg::secureWipeString(kv.second);
                    return;
                }
                for (auto& kv : remembered) omg::secureWipeString(kv.second);
            }

            s->_requiredGuard.markManualPrompt();
            const auto specs = omg::describeRequiredParams(paramNames);
            if (specs.empty()) return;

            NSString* heading = toNS(s->_lastGuacConn.name.empty() ? "Remote Credentials" : s->_lastGuacConn.name);
            NSString* errBanner = s->_lastRequiredError.empty() ? nil : toNS(s->_lastRequiredError);

            [s presentCredentialSheetWithBadge:@"AUTHENTICATION"
                                       heading:heading
                                      subtitle:@"The remote host requires credentials before the session can start."
                                   errorBanner:errBanner
                                  primaryLabel:@"Continue"
                                         specs:specs
                                  showRemember:YES
                                    completion:^(BOOL accepted, BOOL remember, std::vector<std::pair<std::string, std::string>> vals) {
                                        __strong OmgAppDelegate* ms = weakSelf;
                                        if (!ms || ms->_shuttingDown.load() || gen != ms->_sessionGen || !ms->_session
                                            || ms->_sessionState == omg::SessionState::Error
                                            || ms->_sessionState == omg::SessionState::Disconnected) {
                                            for (auto& kv : vals) omg::secureWipeString(kv.second);
                                            return;
                                        }
                                        if (accepted) {
                                            if (remember && !ms->_selectedProfileId.empty() && !ms->_lastGuacConn.id.empty()) {
                                                [ms clearStagedRememberParams];
                                                ms->_pendingRememberProfileId = ms->_selectedProfileId;
                                                ms->_pendingRememberConnId = ms->_lastGuacConn.id;
                                                for (const auto& kv : vals) {
                                                    ms->_pendingRememberParams[kv.first] = kv.second;
                                                }
                                                ms->_hasPendingRememberParams = YES;
                                            } else {
                                                [ms clearStagedRememberParams];
                                            }
                                            ms->_sessionState = omg::SessionState::Waiting;
                                            ms->_sessionHeading = "Authenticating...";
                                            ms->_sessionDetail = "Submitting credentials to remote host...";
                                            [ms updateSessionStatsText];
                                            [ms updateStatusOverlay];
                                            ms->_session->submitRequiredParams(vals);
                                        } else {
                                            [ms clearStagedRememberParams];
                                            ms->_session->cancelRequiredParams();
                                            ms->_sessionState = omg::SessionState::Disconnected;
                                            ms->_sessionHeading = "Authentication cancelled";
                                            ms->_sessionDetail = "You cancelled the credential prompt.";
                                            [ms updateSessionStatsText];
                                            [ms updateStatusOverlay];
                                        }
                                        for (auto& kv : vals) omg::secureWipeString(kv.second);
                                    }];
        });
    };

    cbs.onClipboard = [weakSelf, gen](const std::string& text) {
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* s = weakSelf;
            if (!s || gen != s->_sessionGen || !s->_config.prefs().syncClipboard) return;
            s->_lastRemoteClip = text;
            NSPasteboard* pb = [NSPasteboard generalPasteboard];
            [pb clearContents];
            [pb setString:toNS(text) forType:NSPasteboardTypeString];
            s->_lastPasteboardCount = pb.changeCount;
        });
    };

    cbs.onDesktopName = [weakSelf, gen](const std::string& name) {
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* s = weakSelf;
            if (s && gen == s->_sessionGen && !name.empty()) {
                s->_window.title = toNS("OMG Desktop — " + name);
            }
        });
    };

    return cbs;
}

- (void)connectGuacWithBackingResolution
{
    const double scale = _window ? _window.backingScaleFactor : 2.0;
    const int cw = std::max(640, static_cast<int>(std::round(_metalView.bounds.size.width * scale)));
    const int ch = std::max(480, static_cast<int>(std::round(_metalView.bounds.size.height * scale)));
    const int dpi = static_cast<int>(std::round(96.0 * scale));

    const uint64_t gen = _sessionGen;
    auto guac = std::make_unique<omg::GuacSession>(_http, [self makeSessionCallbacksForGen:gen]);
    guac->connect(
        _activeAuth.baseUrl,
        _activeAuth.authToken,
        _lastGuacConn.id,
        _lastGuacConn.dataSource,
        cw,
        ch,
        dpi,
        _config.prefs().speedMode,
        _lastGuacConn.targetType);
    _sessionUnencrypted = (isHttpUrl(_activeAuth.baseUrl) || guac->isUnencrypted()) ? YES : NO;
    _session = std::move(guac);
    _metalView.session = _session.get();
    [self updateSessionToolbar];
    [self updateSessionStatsText];
    [self updateStatusOverlay];
}

- (void)onLaunchGuacConnection:(id)sender
{
    (void)sender;
    const NSInteger row = _connTable.selectedRow;
    if (row < 0 || static_cast<size_t>(row) >= _filteredConns.size()) return;

    _lastSessionKind = omg::ProfileKind::Guacamole;
    _lastGuacConn = _filteredConns[static_cast<size_t>(row)];
    _lastRequiredError.clear();
    [self enterSessionViewWithTitle:_lastGuacConn.name unencrypted:(isHttpUrl(_activeAuth.baseUrl) ? YES : NO)];
    [self connectGuacWithBackingResolution];
}

- (void)startDirectVnc:(const omg::ServerProfile&)profile
{
    _lastSessionKind = omg::ProfileKind::DirectVnc;
    _lastVncProfile = profile;
    _lastRequiredError.clear();
    [self enterSessionViewWithTitle:profile.name unencrypted:YES];

    const uint64_t gen = _sessionGen;
    auto vnc = std::make_unique<omg::DirectVncSession>([self makeSessionCallbacksForGen:gen]);
    vnc->connect(profile.address, profile.password, _config.prefs().speedMode);
    _sessionUnencrypted = vnc->isUnencrypted() ? YES : NO;
    _session = std::move(vnc);
    _metalView.session = _session.get();
    [self updateSessionToolbar];
    [self updateSessionStatsText];
    [self updateStatusOverlay];
}

- (void)enterSessionViewWithTitle:(const std::string&)title unencrypted:(BOOL)unencrypted
{
    [self stopActiveSession];
    [self resetSessionUiStateWithTitle:title unencrypted:unencrypted];
    _sessionView.frame = _window.contentView.bounds;
    _window.contentView = _sessionView;
    [_sessionView layoutSubtreeIfNeeded];
    _window.title = toNS("OMG Desktop — " + title);
    [self updateSessionToolbar];
    [self updateSessionStatsText];
    [self updateStatusOverlay];
}

- (void)onBackToServers:(id)sender
{
    (void)sender;
    [self stopActiveSession];
    _sessionState = omg::SessionState::Disconnected;
    _sessionHasFirstFrame = NO;
    [_overlaySpinner stopAnimation:nil];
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
        [self enterSessionViewWithTitle:_lastGuacConn.name unencrypted:(isHttpUrl(_activeAuth.baseUrl) ? YES : NO)];
        [self connectGuacWithBackingResolution];
    }
}

- (void)onOverlayRetry:(id)sender
{
    (void)sender;
    if (_sessionIsTokenExpired) {
        [self onBackToServers:nil];
        [self setStatus:"Your Guacamole session token expired — please sign in again." isError:YES];
        [_window makeFirstResponder:_editPass];
    } else {
        [self onReconnect:nil];
    }
}

- (void)onOverlayCancel:(id)sender
{
    (void)sender;
    [self stopActiveSession];
    _sessionState = omg::SessionState::Disconnected;
    _sessionHeading = "Connection cancelled";
    _sessionDetail = "You cancelled the connection attempt.";
    _sessionIsAuthError = NO;
    _sessionIsTokenExpired = NO;
    [self updateSessionStatsText];
    [self updateStatusOverlay];
}

- (void)onToggleSpeed:(id)sender
{
    (void)sender;
    _config.prefs().speedMode = !_config.prefs().speedMode;
    _config.saveVault();
    if (_session) _session->setSpeedMode(_config.prefs().speedMode);
    [self updateSessionToolbar];
}

- (void)onToggleCas:(id)sender
{
    (void)sender;
    _config.prefs().casSharpness = (_config.prefs().casSharpness + 1) % 3;
    _config.saveVault();
    [self updateSessionToolbar];
}

- (void)onToggleSwapCmd:(id)sender
{
    (void)sender;
    _config.prefs().macSwapCmdCtrl = !_config.prefs().macSwapCmdCtrl;
    _config.saveVault();
    [self updateSessionToolbar];
}

- (void)onToggleScale:(id)sender
{
    (void)sender;
    _config.prefs().scaleFit = !_config.prefs().scaleFit;
    _config.saveVault();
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
    [self refreshDiagnosticsPanelForce:NO];

    if (_window.contentView != _sessionView) return;

    [self updateSessionStatsText];
    if (!_statusOverlayView.hidden) {
        [self updateStatusOverlay];
    }

    if (_session && _sessionState == omg::SessionState::Connected && _config.prefs().syncClipboard) {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        if (pb.changeCount != _lastPasteboardCount) {
            _lastPasteboardCount = pb.changeCount;

            // Never leak concealed/transient/auto-generated password-manager pasteboard items!
            NSArray<NSPasteboardType>* types = pb.types;
            const BOOL sensitive =
                [types containsObject:@"org.nspasteboard.ConcealedType"]
                || [types containsObject:@"org.nspasteboard.TransientType"]
                || [types containsObject:@"org.nspasteboard.AutoGeneratedType"]
                || [types containsObject:@"com.agilebits.onepassword"];
            if (sensitive) {
                return;
            }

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

// ============================================================================
// NSTableViewDataSource / Delegate
// ============================================================================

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
        if (up.empty() && c.targetType == "g") up = "POOL";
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
    // Block core dumps so decrypted credentials/tokens are never written to crash dumps
    struct rlimit rl{0, 0};
    setrlimit(RLIMIT_CORE, &rl);

    @autoreleasepool {
        NSApplication* app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        OmgAppDelegate* delegate = [[OmgAppDelegate alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
