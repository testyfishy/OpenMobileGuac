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
#include <cstring>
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

NSView* makeDividerView()
{
    NSView* d = [[NSView alloc] initWithFrame:NSZeroRect];
    d.translatesAutoresizingMaskIntoConstraints = NO;
    d.wantsLayer = YES;
    d.layer.backgroundColor = kBorderColor().CGColor;
    [d.heightAnchor constraintEqualToConstant:1.0].active = YES;
    return d;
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

// Table view that fires doubleAction when Return/Enter is pressed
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

// Helper representing one dynamic field inside the dark credential sheet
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

// Dark window-attached Add / Edit Server sheet controller
typedef NS_ENUM(NSInteger, OmgServerEditorResponse) {
    OmgServerEditorResponseCancel = 0,
    OmgServerEditorResponseSave = 1,
    OmgServerEditorResponseDelete = 2,
};

@interface OmgServerEditorSheetController : NSObject
@property (nonatomic, strong) NSWindow* sheetWindow;
@property (nonatomic, assign) NSWindow* hostWindow;
@property (nonatomic, assign) BOOL isEditing;
@property (nonatomic, assign) BOOL isPassRevealed;
@property (nonatomic, strong) NSSegmentedControl* kindSegment;
@property (nonatomic, strong) NSTextField* errorLabel;
@property (nonatomic, strong) NSTextField* editName;
@property (nonatomic, strong) NSTextField* lblAddr;
@property (nonatomic, strong) NSTextField* editAddr;
@property (nonatomic, strong) NSView* userGroup;
@property (nonatomic, strong) NSTextField* editUser;
@property (nonatomic, strong) NSTextField* lblPass;
@property (nonatomic, strong) NSSecureTextField* editPassSecure;
@property (nonatomic, strong) NSTextField* editPassPlain;
@property (nonatomic, strong) NSButton* btnPassToggle;
@property (nonatomic, strong) NSButton* chkRemember;
@property (nonatomic, strong) NSButton* btnSave;
- (void)applyKindUi;
- (NSString*)currentPassword;
- (void)wipeSecrets;
- (void)onKindChanged:(id)sender;
- (void)onTogglePass:(id)sender;
- (void)onSave:(id)sender;
- (void)onDelete:(id)sender;
- (void)onCancel:(id)sender;
@end

@implementation OmgServerEditorSheetController
- (void)applyKindUi
{
    const BOOL isVnc = (self.kindSegment.selectedSegment == 1);
    self.lblAddr.stringValue = isVnc ? @"VNC HOST & PORT" : @"SERVER URL";
    self.editAddr.placeholderString = isVnc ? @"e.g. 192.168.1.50:5900" : @"e.g. home.example.ts.net:8459";
    self.userGroup.hidden = isVnc;
    self.lblPass.stringValue = isVnc ? @"VNC PASSWORD (OPTIONAL)" : @"PASSWORD";
    if (isVnc) {
        self.btnSave.title = self.isEditing ? @"Save" : @"Save & Connect";
    } else {
        self.btnSave.title = @"Save & Sign In";
    }
}

- (NSString*)currentPassword
{
    if (self.isPassRevealed) {
        return self.editPassPlain.stringValue ?: @"";
    }
    return self.editPassSecure.stringValue ?: @"";
}

- (void)wipeSecrets
{
    if (self.editPassSecure) self.editPassSecure.stringValue = @"";
    if (self.editPassPlain) self.editPassPlain.stringValue = @"";
}

- (void)onKindChanged:(id)sender
{
    (void)sender;
    [self applyKindUi];
}

- (void)onTogglePass:(id)sender
{
    (void)sender;
    if (self.isPassRevealed) {
        self.editPassSecure.stringValue = self.editPassPlain.stringValue ?: @"";
        self.editPassPlain.stringValue = @"";
        self.editPassPlain.hidden = YES;
        self.editPassSecure.hidden = NO;
        self.isPassRevealed = NO;
        self.btnPassToggle.title = @"Show";
        [self.sheetWindow makeFirstResponder:self.editPassSecure];
    } else {
        self.editPassPlain.stringValue = self.editPassSecure.stringValue ?: @"";
        self.editPassSecure.stringValue = @"";
        self.editPassSecure.hidden = YES;
        self.editPassPlain.hidden = NO;
        self.isPassRevealed = YES;
        self.btnPassToggle.title = @"Hide";
        [self.sheetWindow makeFirstResponder:self.editPassPlain];
    }
}

- (void)onSave:(id)sender
{
    (void)sender;
    const std::string addr = omg::trim(fromNS(self.editAddr.stringValue));
    if (addr.empty()) {
        const BOOL isVnc = (self.kindSegment.selectedSegment == 1);
        self.errorLabel.stringValue = isVnc
            ? @"Please enter a VNC host and port (e.g. 192.168.1.50:5900)."
            : @"Please enter your Apache Guacamole server URL.";
        self.errorLabel.hidden = NO;
        [self.sheetWindow makeFirstResponder:self.editAddr];
        return;
    }
    if (self.hostWindow && self.sheetWindow) {
        [self.hostWindow endSheet:self.sheetWindow returnCode:OmgServerEditorResponseSave];
    }
}

- (void)onDelete:(id)sender
{
    (void)sender;
    if (self.hostWindow && self.sheetWindow) {
        [self.hostWindow endSheet:self.sheetWindow returnCode:OmgServerEditorResponseDelete];
    }
}

- (void)onCancel:(id)sender
{
    (void)sender;
    if (self.hostWindow && self.sheetWindow) {
        [self.hostWindow endSheet:self.sheetWindow returnCode:OmgServerEditorResponseCancel];
    }
}
@end

// Dark window-attached Settings sheet controller
typedef NS_ENUM(NSInteger, OmgSettingsResponse) {
    OmgSettingsResponseClose = 0,
    OmgSettingsResponseAddServer = 1,
    OmgSettingsResponseEditServer = 2,
    OmgSettingsResponseDeleteServer = 3,
    OmgSettingsResponseOpenLog = 4,
    OmgSettingsResponseClearAll = 5,
};

@interface OmgSettingsSheetController : NSObject
@property (nonatomic, strong) NSWindow* sheetWindow;
@property (nonatomic, assign) NSWindow* hostWindow;
@property (nonatomic, copy) void (^onSpeedToggle)(BOOL enabled);
@property (nonatomic, copy) void (^onCasChanged)(int level);
@property (nonatomic, copy) void (^onFitToggle)(BOOL enabled);
@property (nonatomic, copy) void (^onClipToggle)(BOOL enabled);
@property (nonatomic, copy) void (^onSwapCmdToggle)(BOOL enabled);
- (void)onAddServer:(id)sender;
- (void)onEditServer:(id)sender;
- (void)onDeleteServer:(id)sender;
- (void)onOpenLog:(id)sender;
- (void)onClearAll:(id)sender;
- (void)onDone:(id)sender;
- (void)onSpeedChanged:(NSButton*)sender;
- (void)onCasSegment:(NSSegmentedControl*)sender;
- (void)onFitChanged:(NSButton*)sender;
- (void)onClipChanged:(NSButton*)sender;
- (void)onSwapCmdChanged:(NSButton*)sender;
@end

@implementation OmgSettingsSheetController
- (void)finishWith:(OmgSettingsResponse)code
{
    if (self.hostWindow && self.sheetWindow) {
        [self.hostWindow endSheet:self.sheetWindow returnCode:code];
    }
}
- (void)onAddServer:(id)sender { (void)sender; [self finishWith:OmgSettingsResponseAddServer]; }
- (void)onEditServer:(id)sender { (void)sender; [self finishWith:OmgSettingsResponseEditServer]; }
- (void)onDeleteServer:(id)sender { (void)sender; [self finishWith:OmgSettingsResponseDeleteServer]; }
- (void)onOpenLog:(id)sender { (void)sender; [self finishWith:OmgSettingsResponseOpenLog]; }
- (void)onClearAll:(id)sender { (void)sender; [self finishWith:OmgSettingsResponseClearAll]; }
- (void)onDone:(id)sender { (void)sender; [self finishWith:OmgSettingsResponseClose]; }
- (void)onSpeedChanged:(NSButton*)sender { if (self.onSpeedToggle) self.onSpeedToggle(sender.state == NSControlStateValueOn); }
- (void)onCasSegment:(NSSegmentedControl*)sender { if (self.onCasChanged) self.onCasChanged(static_cast<int>(sender.selectedSegment)); }
- (void)onFitChanged:(NSButton*)sender { if (self.onFitToggle) self.onFitToggle(sender.state == NSControlStateValueOn); }
- (void)onClipChanged:(NSButton*)sender { if (self.onClipToggle) self.onClipToggle(sender.state == NSControlStateValueOn); }
- (void)onSwapCmdChanged:(NSButton*)sender { if (self.onSwapCmdToggle) self.onSwapCmdToggle(sender.state == NSControlStateValueOn); }
@end

@interface OmgAppDelegate : NSObject <NSApplicationDelegate, NSTableViewDataSource, NSTableViewDelegate, NSWindowDelegate, NSTextFieldDelegate>
@end

@implementation OmgAppDelegate {
    NSWindow* _window;
    NSView* _onboardingView;
    NSView* _launcherView;
    NSView* _sessionView;
    OmgMetalView* _metalView;

    // State A — First-Run Onboarding controls
    NSSegmentedControl* _obKindSegment;
    NSTextField* _obEditName;
    NSTextField* _obLblAddr;
    NSTextField* _obEditAddr;
    NSView* _obUserGroup;
    NSTextField* _obEditUser;
    NSTextField* _obLblPass;
    NSSecureTextField* _obEditPassSecure;
    NSTextField* _obEditPassPlain;
    NSButton* _obBtnPassToggle;
    BOOL _obPassRevealed;
    NSButton* _obChkRemember;
    NSButton* _obBtnPrimary;
    NSTextField* _obStatus;

    // State B — Everyday Launcher controls (Left sidebar + Full-height Right pane)
    OmgActionTableView* _profileTable;
    BOOL _suppressProfileSel;
    NSTextField* _rightProtoPill;
    NSTextField* _rightTitle;
    NSTextField* _rightAddr;
    NSTextField* _editFilter;
    NSLayoutConstraint* _filterWidthConstraint;
    NSButton* _btnRightRefresh;
    NSButton* _btnRightEdit;

    // Right pane Guac container
    NSView* _rightGuacContainer;
    NSScrollView* _connScroll;
    OmgActionTableView* _connTable;
    NSTextField* _lblConnsEmpty;
    NSButton* _btnOpenConn;

    // Right pane Direct VNC container
    NSView* _rightVncContainer;
    NSTextField* _vncHeroTitle;
    NSTextField* _vncHeroAddr;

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

    // Retained active sheet controllers
    OmgCredSheetController* _activeSheetCtrl;
    OmgServerEditorSheetController* _activeServerSheetCtrl;
    OmgSettingsSheetController* _activeSettingsSheetCtrl;

    omg::ConfigStore _config;
    omg::HttpClient _http;
    std::string _selectedProfileId;
    std::string _activeAuthProfileId;
    std::string _authInProgressProfileId;
    std::string _queuedSignInProfileId;
    std::string _lastSignInErrorProfileId;
    std::string _lastSignInError;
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
    [appMenu addItemWithTitle:@"Settings..." action:@selector(onOpenSettings:) keyEquivalent:@","];
    [appMenu addItemWithTitle:@"Add Server..." action:@selector(onAddServer:) keyEquivalent:@"n"];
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
    _obPassRevealed = NO;
    _suppressProfileSel = NO;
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

    [self buildOnboardingUi];
    [self buildLauncherUi];
    [self buildSessionUi];

    [self syncLauncherContentView];
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];

    if (!_config.profiles().empty()) {
        [self reloadProfileTable];
        [self selectProfileById:_config.profiles()[0].id autoLoad:YES];
    } else {
        [self applyOnboardingKindUi];
        [_window makeFirstResponder:_obEditAddr];
    }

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
    if (_metalView && _session && _sessionState == omg::SessionState::Connected) {
        [_metalView releaseAllInputs];
    }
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

    if (!_activeAuth.authToken.empty() && !_activeAuth.baseUrl.empty()) {
        omg::guacLogout(_http, _activeAuth);
    }
    omg::secureWipeString(_activeAuth.authToken);
    omg::secureWipeString(_lastVncProfile.password);
    [self clearStagedRememberParams];
    if (_obEditPassSecure) _obEditPassSecure.stringValue = @"";
    if (_obEditPassPlain) _obEditPassPlain.stringValue = @"";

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

// ============================================================================
// State A — First-Run Onboarding View (when no servers exist yet)
// ============================================================================

- (void)buildOnboardingUi
{
    _onboardingView = [[NSView alloc] initWithFrame:_window.contentView.bounds];
    _onboardingView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    NSView* card = makeCardView(12.0);
    [_onboardingView addSubview:card];

    NSStackView* stack = [[NSStackView alloc] initWithFrame:NSZeroRect];
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 10;

    // Centered hero header (icon + welcome title + subtitle)
    NSStackView* hdrStack = [[NSStackView alloc] initWithFrame:NSZeroRect];
    hdrStack.translatesAutoresizingMaskIntoConstraints = NO;
    hdrStack.orientation = NSUserInterfaceLayoutOrientationVertical;
    hdrStack.alignment = NSLayoutAttributeCenterX;
    hdrStack.spacing = 6;

    NSImage* appIcon = NSApp.applicationIconImage;
    if (appIcon) {
        NSImageView* iconView = [[NSImageView alloc] initWithFrame:NSZeroRect];
        iconView.translatesAutoresizingMaskIntoConstraints = NO;
        iconView.image = appIcon;
        iconView.imageScaling = NSImageScaleProportionallyUpOrDown;
        [iconView.widthAnchor constraintEqualToConstant:44].active = YES;
        [iconView.heightAnchor constraintEqualToConstant:44].active = YES;
        [hdrStack addArrangedSubview:iconView];
    }

    NSTextField* title = [self makeLabel:@"Welcome to OpenMobileGuac Desktop" size:18 bold:YES muted:NO];
    title.alignment = NSTextAlignmentCenter;
    NSTextField* subtitle = [self makeLabel:@"Add your Apache Guacamole server or a Direct VNC host to get started." size:12 bold:NO muted:YES];
    subtitle.alignment = NSTextAlignmentCenter;
    subtitle.maximumNumberOfLines = 2;
    subtitle.lineBreakMode = NSLineBreakByWordWrapping;
    [hdrStack addArrangedSubview:title];
    [hdrStack addArrangedSubview:subtitle];

    [stack addArrangedSubview:hdrStack];
    [hdrStack.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;
    [stack setCustomSpacing:16 afterView:hdrStack];

    _obKindSegment = [NSSegmentedControl segmentedControlWithLabels:@[@"Apache Guacamole", @"Direct VNC"]
                                                       trackingMode:NSSegmentSwitchTrackingSelectOne
                                                             target:self
                                                             action:@selector(onOnboardingKindChanged:)];
    _obKindSegment.translatesAutoresizingMaskIntoConstraints = NO;
    _obKindSegment.selectedSegment = 0;
    [stack addArrangedSubview:_obKindSegment];
    [_obKindSegment.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;
    [stack setCustomSpacing:14 afterView:_obKindSegment];

    NSTextField* lName = [self makeLabel:@"LABEL" size:10 bold:YES muted:YES];
    _obEditName = [[NSTextField alloc] initWithFrame:NSZeroRect];
    _obEditName.translatesAutoresizingMaskIntoConstraints = NO;
    _obEditName.placeholderString = @"e.g. Home Server";
    _obEditName.target = self;
    _obEditName.action = @selector(onSubmitOnboarding:);
    [stack addArrangedSubview:lName];
    [stack addArrangedSubview:_obEditName];
    [_obEditName.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    _obLblAddr = [self makeLabel:@"SERVER URL" size:10 bold:YES muted:YES];
    _obEditAddr = [[NSTextField alloc] initWithFrame:NSZeroRect];
    _obEditAddr.translatesAutoresizingMaskIntoConstraints = NO;
    _obEditAddr.placeholderString = @"e.g. home.example.ts.net:8459";
    _obEditAddr.target = self;
    _obEditAddr.action = @selector(onSubmitOnboarding:);
    [stack addArrangedSubview:_obLblAddr];
    [stack addArrangedSubview:_obEditAddr];
    [_obEditAddr.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    // Username container (cleanly collapses when hidden in Direct VNC mode)
    NSStackView* userGroup = [[NSStackView alloc] initWithFrame:NSZeroRect];
    userGroup.translatesAutoresizingMaskIntoConstraints = NO;
    userGroup.orientation = NSUserInterfaceLayoutOrientationVertical;
    userGroup.alignment = NSLayoutAttributeLeading;
    userGroup.spacing = 6;
    NSTextField* lUser = [self makeLabel:@"USERNAME" size:10 bold:YES muted:YES];
    _obEditUser = [[NSTextField alloc] initWithFrame:NSZeroRect];
    _obEditUser.translatesAutoresizingMaskIntoConstraints = NO;
    _obEditUser.placeholderString = @"Username";
    _obEditUser.target = self;
    _obEditUser.action = @selector(onSubmitOnboarding:);
    [userGroup addArrangedSubview:lUser];
    [userGroup addArrangedSubview:_obEditUser];
    [_obEditUser.widthAnchor constraintEqualToAnchor:userGroup.widthAnchor].active = YES;
    _obUserGroup = userGroup;
    [stack addArrangedSubview:_obUserGroup];
    [_obUserGroup.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    // Password + Show/Hide toggle
    _obLblPass = [self makeLabel:@"PASSWORD" size:10 bold:YES muted:YES];
    [stack addArrangedSubview:_obLblPass];

    NSView* passRow = [[NSView alloc] initWithFrame:NSZeroRect];
    passRow.translatesAutoresizingMaskIntoConstraints = NO;
    _obEditPassSecure = [[NSSecureTextField alloc] initWithFrame:NSZeroRect];
    _obEditPassSecure.translatesAutoresizingMaskIntoConstraints = NO;
    _obEditPassSecure.placeholderString = @"Password";
    _obEditPassSecure.target = self;
    _obEditPassSecure.action = @selector(onSubmitOnboarding:);

    _obEditPassPlain = [[NSTextField alloc] initWithFrame:NSZeroRect];
    _obEditPassPlain.translatesAutoresizingMaskIntoConstraints = NO;
    _obEditPassPlain.placeholderString = @"Password";
    _obEditPassPlain.hidden = YES;
    _obEditPassPlain.target = self;
    _obEditPassPlain.action = @selector(onSubmitOnboarding:);

    _obBtnPassToggle = [self makeButton:@"Show" action:@selector(onOnboardingTogglePass:) primary:NO];

    [passRow addSubview:_obEditPassSecure];
    [passRow addSubview:_obEditPassPlain];
    [passRow addSubview:_obBtnPassToggle];
    [NSLayoutConstraint activateConstraints:@[
        [_obEditPassSecure.leadingAnchor constraintEqualToAnchor:passRow.leadingAnchor],
        [_obEditPassSecure.topAnchor constraintEqualToAnchor:passRow.topAnchor],
        [_obEditPassSecure.bottomAnchor constraintEqualToAnchor:passRow.bottomAnchor],
        [_obEditPassSecure.trailingAnchor constraintEqualToAnchor:_obBtnPassToggle.leadingAnchor constant:-6],

        [_obEditPassPlain.leadingAnchor constraintEqualToAnchor:_obEditPassSecure.leadingAnchor],
        [_obEditPassPlain.trailingAnchor constraintEqualToAnchor:_obEditPassSecure.trailingAnchor],
        [_obEditPassPlain.topAnchor constraintEqualToAnchor:_obEditPassSecure.topAnchor],
        [_obEditPassPlain.bottomAnchor constraintEqualToAnchor:_obEditPassSecure.bottomAnchor],

        [_obBtnPassToggle.trailingAnchor constraintEqualToAnchor:passRow.trailingAnchor],
        [_obBtnPassToggle.centerYAnchor constraintEqualToAnchor:_obEditPassSecure.centerYAnchor],
        [_obBtnPassToggle.widthAnchor constraintEqualToConstant:58],
    ]];
    [stack addArrangedSubview:passRow];
    [passRow.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    _obChkRemember = [NSButton checkboxWithTitle:@"Remember password (encrypted vault)" target:nil action:nil];
    _obChkRemember.translatesAutoresizingMaskIntoConstraints = NO;
    _obChkRemember.state = NSControlStateValueOn;
    [stack addArrangedSubview:_obChkRemember];
    [stack setCustomSpacing:14 afterView:_obChkRemember];

    _obBtnPrimary = [self makeButton:@"Save & Sign In" action:@selector(onSubmitOnboarding:) primary:YES];
    _obBtnPrimary.controlSize = NSControlSizeLarge;
    [stack addArrangedSubview:_obBtnPrimary];
    [_obBtnPrimary.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    _obStatus = [self makeLabel:@"" size:11 bold:NO muted:YES];
    _obStatus.alignment = NSTextAlignmentCenter;
    [stack addArrangedSubview:_obStatus];
    [_obStatus.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    [card addSubview:stack];

    // Compact footer at bottom of window
    NSTextField* obStorage = [self makeLabel:toNS(_config.storageLabel()) size:11 bold:NO muted:YES];
    NSButton* obLogBtn = [self makeButton:@"Log" action:@selector(onOpenDiagnostics:) primary:NO];
    [_onboardingView addSubview:obStorage];
    [_onboardingView addSubview:obLogBtn];

    [NSLayoutConstraint activateConstraints:@[
        [card.centerXAnchor constraintEqualToAnchor:_onboardingView.centerXAnchor],
        [card.centerYAnchor constraintEqualToAnchor:_onboardingView.centerYAnchor constant:-12],
        [card.widthAnchor constraintEqualToConstant:520],

        [stack.topAnchor constraintEqualToAnchor:card.topAnchor constant:26],
        [stack.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-22],
        [stack.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:28],
        [stack.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-28],

        [obStorage.leadingAnchor constraintEqualToAnchor:_onboardingView.leadingAnchor constant:20],
        [obStorage.bottomAnchor constraintEqualToAnchor:_onboardingView.bottomAnchor constant:-14],

        [obLogBtn.trailingAnchor constraintEqualToAnchor:_onboardingView.trailingAnchor constant:-20],
        [obLogBtn.centerYAnchor constraintEqualToAnchor:obStorage.centerYAnchor],
    ]];
}

// ============================================================================
// State B — Everyday Launcher View (Left Column + Full-Height Right Pane)
// ============================================================================

- (void)buildLauncherUi
{
    _launcherView = [[NSView alloc] initWithFrame:_window.contentView.bounds];
    _launcherView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    NSView* sidebarCard = makeCardView(10.0);
    NSView* rightCard = makeCardView(10.0);
    _lblStatus = [self makeLabel:@"" size:11 bold:NO muted:YES];

    [_launcherView addSubview:sidebarCard];
    [_launcherView addSubview:rightCard];
    [_launcherView addSubview:_lblStatus];

    // ---- Left Column (~270pt wide) ----
    NSImageView* sideIcon = [[NSImageView alloc] initWithFrame:NSZeroRect];
    sideIcon.translatesAutoresizingMaskIntoConstraints = NO;
    sideIcon.image = NSApp.applicationIconImage;
    sideIcon.imageScaling = NSImageScaleProportionallyUpOrDown;

    NSTextField* brand = [self makeLabel:@"OpenMobileGuac" size:14 bold:YES muted:NO];
    NSTextField* verBadge = makePillBadge(
        [NSString stringWithFormat:@"v%s", OMG_DESKTOP_VERSION], kBgSurface2(), kTextMuted());
    verBadge.layer.borderColor = kBorderColor().CGColor;

    NSTextField* serversHdr = [self makeLabel:@"SERVERS" size:10 bold:YES muted:YES];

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
    _profileTable.doubleAction = @selector(onProfileDoubleClick:);
    _profileTable.target = self;
    pScroll.documentView = _profileTable;

    NSButton* btnAdd = [self makeButton:@"+ Add Server" action:@selector(onAddServer:) primary:YES];
    NSButton* btnSettings = [self makeButton:@"Settings" action:@selector(onOpenSettings:) primary:NO];

    [sidebarCard addSubview:sideIcon];
    [sidebarCard addSubview:brand];
    [sidebarCard addSubview:verBadge];
    [sidebarCard addSubview:serversHdr];
    [sidebarCard addSubview:pScroll];
    [sidebarCard addSubview:btnAdd];
    [sidebarCard addSubview:btnSettings];

    [NSLayoutConstraint activateConstraints:@[
        [sideIcon.topAnchor constraintEqualToAnchor:sidebarCard.topAnchor constant:16],
        [sideIcon.leadingAnchor constraintEqualToAnchor:sidebarCard.leadingAnchor constant:14],
        [sideIcon.widthAnchor constraintEqualToConstant:26],
        [sideIcon.heightAnchor constraintEqualToConstant:26],

        [brand.centerYAnchor constraintEqualToAnchor:sideIcon.centerYAnchor],
        [brand.leadingAnchor constraintEqualToAnchor:sideIcon.trailingAnchor constant:8],

        [verBadge.centerYAnchor constraintEqualToAnchor:sideIcon.centerYAnchor],
        [verBadge.trailingAnchor constraintEqualToAnchor:sidebarCard.trailingAnchor constant:-14],
        [verBadge.widthAnchor constraintGreaterThanOrEqualToConstant:46],
        [verBadge.heightAnchor constraintEqualToConstant:18],

        [serversHdr.topAnchor constraintEqualToAnchor:sideIcon.bottomAnchor constant:16],
        [serversHdr.leadingAnchor constraintEqualToAnchor:sidebarCard.leadingAnchor constant:14],

        [pScroll.topAnchor constraintEqualToAnchor:serversHdr.bottomAnchor constant:8],
        [pScroll.leadingAnchor constraintEqualToAnchor:sidebarCard.leadingAnchor constant:12],
        [pScroll.trailingAnchor constraintEqualToAnchor:sidebarCard.trailingAnchor constant:-12],
        [pScroll.bottomAnchor constraintEqualToAnchor:btnAdd.topAnchor constant:-12],

        [btnAdd.leadingAnchor constraintEqualToAnchor:sidebarCard.leadingAnchor constant:12],
        [btnAdd.bottomAnchor constraintEqualToAnchor:sidebarCard.bottomAnchor constant:-14],

        [btnSettings.leadingAnchor constraintEqualToAnchor:btnAdd.trailingAnchor constant:8],
        [btnSettings.trailingAnchor constraintEqualToAnchor:sidebarCard.trailingAnchor constant:-12],
        [btnSettings.centerYAnchor constraintEqualToAnchor:btnAdd.centerYAnchor],
        [btnSettings.widthAnchor constraintEqualToConstant:82],
    ]];

    // ---- Full-Height Right Pane (NO top credential form!) ----
    _rightProtoPill = makePillBadge(@"GUAC", kAccentSoft(), kAccentColor());
    _rightTitle = [self makeLabel:@"Server" size:15 bold:YES muted:NO];
    _rightTitle.lineBreakMode = NSLineBreakByTruncatingTail;
    _rightAddr = [self makeLabel:@"" size:11 bold:NO muted:YES];
    _rightAddr.lineBreakMode = NSLineBreakByTruncatingTail;

    _editFilter = [[NSTextField alloc] initWithFrame:NSZeroRect];
    _editFilter.translatesAutoresizingMaskIntoConstraints = NO;
    _editFilter.placeholderString = @"Filter...";
    _editFilter.delegate = self;

    _btnRightRefresh = [self makeButton:@"Refresh" action:@selector(onRightPrimaryAction:) primary:NO];
    _btnRightEdit = [self makeButton:@"Edit" action:@selector(onEditSelectedServer:) primary:NO];

    NSView* divider = makeDividerView();

    [rightCard addSubview:_rightProtoPill];
    [rightCard addSubview:_rightTitle];
    [rightCard addSubview:_rightAddr];
    [rightCard addSubview:_editFilter];
    [rightCard addSubview:_btnRightRefresh];
    [rightCard addSubview:_btnRightEdit];
    [rightCard addSubview:divider];

    // Right Guacamole body container
    _rightGuacContainer = [[NSView alloc] initWithFrame:NSZeroRect];
    _rightGuacContainer.translatesAutoresizingMaskIntoConstraints = NO;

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

    _lblConnsEmpty = [self makeLabel:@"Signing in..." size:13 bold:NO muted:YES];
    _lblConnsEmpty.alignment = NSTextAlignmentCenter;
    _lblConnsEmpty.maximumNumberOfLines = 4;
    _lblConnsEmpty.lineBreakMode = NSLineBreakByWordWrapping;

    _btnOpenConn = [self makeButton:@"Open Selected Connection" action:@selector(onLaunchGuacConnection:) primary:YES];
    _btnOpenConn.enabled = NO;

    NSTextField* guacStorage = [self makeLabel:toNS(_config.storageLabel()) size:11 bold:NO muted:YES];
    NSButton* guacLogBtn = [self makeButton:@"Log" action:@selector(onOpenDiagnostics:) primary:NO];

    [_rightGuacContainer addSubview:_connScroll];
    [_rightGuacContainer addSubview:_lblConnsEmpty];
    [_rightGuacContainer addSubview:_btnOpenConn];
    [_rightGuacContainer addSubview:guacStorage];
    [_rightGuacContainer addSubview:guacLogBtn];

    [NSLayoutConstraint activateConstraints:@[
        [_connScroll.topAnchor constraintEqualToAnchor:_rightGuacContainer.topAnchor],
        [_connScroll.leadingAnchor constraintEqualToAnchor:_rightGuacContainer.leadingAnchor],
        [_connScroll.trailingAnchor constraintEqualToAnchor:_rightGuacContainer.trailingAnchor],
        [_connScroll.bottomAnchor constraintEqualToAnchor:_btnOpenConn.topAnchor constant:-12],

        [_lblConnsEmpty.centerXAnchor constraintEqualToAnchor:_connScroll.centerXAnchor],
        [_lblConnsEmpty.centerYAnchor constraintEqualToAnchor:_connScroll.centerYAnchor],
        [_lblConnsEmpty.widthAnchor constraintLessThanOrEqualToAnchor:_connScroll.widthAnchor constant:-40],

        [_btnOpenConn.leadingAnchor constraintEqualToAnchor:_rightGuacContainer.leadingAnchor],
        [_btnOpenConn.bottomAnchor constraintEqualToAnchor:_rightGuacContainer.bottomAnchor],

        [guacLogBtn.trailingAnchor constraintEqualToAnchor:_rightGuacContainer.trailingAnchor],
        [guacLogBtn.centerYAnchor constraintEqualToAnchor:_btnOpenConn.centerYAnchor],

        [guacStorage.trailingAnchor constraintEqualToAnchor:guacLogBtn.leadingAnchor constant:-12],
        [guacStorage.centerYAnchor constraintEqualToAnchor:_btnOpenConn.centerYAnchor],
    ]];

    // Right Direct VNC body container
    _rightVncContainer = [[NSView alloc] initWithFrame:NSZeroRect];
    _rightVncContainer.translatesAutoresizingMaskIntoConstraints = NO;
    _rightVncContainer.hidden = YES;

    NSView* vncHero = [[NSView alloc] initWithFrame:NSZeroRect];
    vncHero.translatesAutoresizingMaskIntoConstraints = NO;
    vncHero.wantsLayer = YES;
    vncHero.layer.backgroundColor = kBgWindow().CGColor;
    vncHero.layer.borderColor = kBorderColor().CGColor;
    vncHero.layer.borderWidth = 1.0;
    vncHero.layer.cornerRadius = 12.0;

    NSStackView* vncStack = [[NSStackView alloc] initWithFrame:NSZeroRect];
    vncStack.translatesAutoresizingMaskIntoConstraints = NO;
    vncStack.orientation = NSUserInterfaceLayoutOrientationVertical;
    vncStack.alignment = NSLayoutAttributeCenterX;
    vncStack.spacing = 10;

    NSTextField* vncPill = makePillBadge(@"DIRECT VNC · RFB 3.8", kSkySoft(), kSkyText());
    [vncPill.widthAnchor constraintGreaterThanOrEqualToConstant:152].active = YES;
    [vncPill.heightAnchor constraintEqualToConstant:22].active = YES;

    _vncHeroTitle = [self makeLabel:@"Direct VNC Host" size:18 bold:YES muted:NO];
    _vncHeroTitle.alignment = NSTextAlignmentCenter;

    _vncHeroAddr = [self makeLabel:@"" size:12 bold:NO muted:NO];
    _vncHeroAddr.font = [NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
    _vncHeroAddr.textColor = kAccentColor();
    _vncHeroAddr.alignment = NSTextAlignmentCenter;

    NSTextField* vncInfo = [self makeLabel:@"TCP Direct VNC  ·  AMD CAS  ·  Lossless Text Settle" size:12 bold:NO muted:YES];
    vncInfo.alignment = NSTextAlignmentCenter;

    NSTextField* vncNote = [self makeLabel:@"Direct VNC uses unencrypted TCP — recommended over Tailscale, WireGuard, or LAN." size:11 bold:NO muted:YES];
    vncNote.alignment = NSTextAlignmentCenter;
    vncNote.maximumNumberOfLines = 2;
    vncNote.lineBreakMode = NSLineBreakByWordWrapping;

    NSButton* btnVncConn = [self makeButton:@"Connect Now" action:@selector(onConnectVncSelected:) primary:YES];
    btnVncConn.controlSize = NSControlSizeLarge;
    NSButton* btnVncEdit = [self makeButton:@"Edit Host" action:@selector(onEditSelectedServer:) primary:NO];
    btnVncEdit.controlSize = NSControlSizeLarge;

    NSStackView* vncBtns = [NSStackView stackViewWithViews:@[btnVncConn, btnVncEdit]];
    vncBtns.translatesAutoresizingMaskIntoConstraints = NO;
    vncBtns.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    vncBtns.spacing = 10;

    [vncStack addArrangedSubview:vncPill];
    [vncStack addArrangedSubview:_vncHeroTitle];
    [vncStack addArrangedSubview:_vncHeroAddr];
    [vncStack addArrangedSubview:vncInfo];
    [vncStack addArrangedSubview:vncNote];
    [vncStack setCustomSpacing:16 afterView:vncNote];
    [vncStack addArrangedSubview:vncBtns];
    [vncHero addSubview:vncStack];

    NSTextField* vncStorage = [self makeLabel:toNS(_config.storageLabel()) size:11 bold:NO muted:YES];
    NSButton* vncLogBtn = [self makeButton:@"Log" action:@selector(onOpenDiagnostics:) primary:NO];

    [_rightVncContainer addSubview:vncHero];
    [_rightVncContainer addSubview:vncStorage];
    [_rightVncContainer addSubview:vncLogBtn];

    [NSLayoutConstraint activateConstraints:@[
        [vncHero.centerXAnchor constraintEqualToAnchor:_rightVncContainer.centerXAnchor],
        [vncHero.centerYAnchor constraintEqualToAnchor:_rightVncContainer.centerYAnchor constant:-16],
        [vncHero.widthAnchor constraintEqualToConstant:440],

        [vncStack.topAnchor constraintEqualToAnchor:vncHero.topAnchor constant:24],
        [vncStack.bottomAnchor constraintEqualToAnchor:vncHero.bottomAnchor constant:-24],
        [vncStack.leadingAnchor constraintEqualToAnchor:vncHero.leadingAnchor constant:24],
        [vncStack.trailingAnchor constraintEqualToAnchor:vncHero.trailingAnchor constant:-24],

        [vncStorage.leadingAnchor constraintEqualToAnchor:_rightVncContainer.leadingAnchor],
        [vncStorage.bottomAnchor constraintEqualToAnchor:_rightVncContainer.bottomAnchor constant:-4],

        [vncLogBtn.trailingAnchor constraintEqualToAnchor:_rightVncContainer.trailingAnchor],
        [vncLogBtn.centerYAnchor constraintEqualToAnchor:vncStorage.centerYAnchor],
    ]];

    [rightCard addSubview:_rightGuacContainer];
    [rightCard addSubview:_rightVncContainer];

    [NSLayoutConstraint activateConstraints:@[
        [_rightProtoPill.topAnchor constraintEqualToAnchor:rightCard.topAnchor constant:16],
        [_rightProtoPill.leadingAnchor constraintEqualToAnchor:rightCard.leadingAnchor constant:16],
        [_rightProtoPill.widthAnchor constraintEqualToConstant:46],
        [_rightProtoPill.heightAnchor constraintEqualToConstant:20],

        [_rightTitle.centerYAnchor constraintEqualToAnchor:_rightProtoPill.centerYAnchor],
        [_rightTitle.leadingAnchor constraintEqualToAnchor:_rightProtoPill.trailingAnchor constant:10],
        [_rightTitle.trailingAnchor constraintLessThanOrEqualToAnchor:_editFilter.leadingAnchor constant:-12],

        [_rightAddr.topAnchor constraintEqualToAnchor:_rightProtoPill.bottomAnchor constant:4],
        [_rightAddr.leadingAnchor constraintEqualToAnchor:rightCard.leadingAnchor constant:16],
        [_rightAddr.trailingAnchor constraintLessThanOrEqualToAnchor:_editFilter.leadingAnchor constant:-12],

        [_btnRightEdit.topAnchor constraintEqualToAnchor:rightCard.topAnchor constant:18],
        [_btnRightEdit.trailingAnchor constraintEqualToAnchor:rightCard.trailingAnchor constant:-16],

        [_btnRightRefresh.centerYAnchor constraintEqualToAnchor:_btnRightEdit.centerYAnchor],
        [_btnRightRefresh.trailingAnchor constraintEqualToAnchor:_btnRightEdit.leadingAnchor constant:-8],

        [_editFilter.centerYAnchor constraintEqualToAnchor:_btnRightEdit.centerYAnchor],
        [_editFilter.trailingAnchor constraintEqualToAnchor:_btnRightRefresh.leadingAnchor constant:-8],
        (_filterWidthConstraint = [_editFilter.widthAnchor constraintEqualToConstant:190]),

        [divider.topAnchor constraintEqualToAnchor:_rightAddr.bottomAnchor constant:12],
        [divider.leadingAnchor constraintEqualToAnchor:rightCard.leadingAnchor constant:16],
        [divider.trailingAnchor constraintEqualToAnchor:rightCard.trailingAnchor constant:-16],

        [_rightGuacContainer.topAnchor constraintEqualToAnchor:divider.bottomAnchor constant:14],
        [_rightGuacContainer.leadingAnchor constraintEqualToAnchor:rightCard.leadingAnchor constant:16],
        [_rightGuacContainer.trailingAnchor constraintEqualToAnchor:rightCard.trailingAnchor constant:-16],
        [_rightGuacContainer.bottomAnchor constraintEqualToAnchor:rightCard.bottomAnchor constant:-14],

        [_rightVncContainer.topAnchor constraintEqualToAnchor:divider.bottomAnchor constant:14],
        [_rightVncContainer.leadingAnchor constraintEqualToAnchor:rightCard.leadingAnchor constant:16],
        [_rightVncContainer.trailingAnchor constraintEqualToAnchor:rightCard.trailingAnchor constant:-16],
        [_rightVncContainer.bottomAnchor constraintEqualToAnchor:rightCard.bottomAnchor constant:-14],

        // Top-level split
        [sidebarCard.topAnchor constraintEqualToAnchor:_launcherView.topAnchor constant:16],
        [sidebarCard.leadingAnchor constraintEqualToAnchor:_launcherView.leadingAnchor constant:16],
        [sidebarCard.bottomAnchor constraintEqualToAnchor:_lblStatus.topAnchor constant:-8],
        [sidebarCard.widthAnchor constraintEqualToConstant:270],

        [rightCard.topAnchor constraintEqualToAnchor:_launcherView.topAnchor constant:16],
        [rightCard.leadingAnchor constraintEqualToAnchor:sidebarCard.trailingAnchor constant:14],
        [rightCard.trailingAnchor constraintEqualToAnchor:_launcherView.trailingAnchor constant:-16],
        [rightCard.bottomAnchor constraintEqualToAnchor:sidebarCard.bottomAnchor],

        [_lblStatus.leadingAnchor constraintEqualToAnchor:_launcherView.leadingAnchor constant:18],
        [_lblStatus.trailingAnchor constraintEqualToAnchor:_launcherView.trailingAnchor constant:-18],
        [_lblStatus.bottomAnchor constraintEqualToAnchor:_launcherView.bottomAnchor constant:-10],
    ]];
}

// ============================================================================
// Session View
// ============================================================================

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
        // Strictly gate resize instructions on Connected state
        if (s && s->_session && s->_sessionState == omg::SessionState::Connected) {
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
// Dark Window-Attached Sheets: Credentials, Server Editor, Settings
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

- (void)presentServerEditorSheetForProfile:(const omg::ServerProfile*)existing
                               initialKind:(omg::ProfileKind)initialKind
{
    const BOOL isEditing = (existing != nullptr);
    const std::string editId = existing ? existing->id : "";

    NSWindow* sheet = [[NSWindow alloc]
        initWithContentRect:NSMakeRect(0, 0, 476, 380)
                  styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable)
                    backing:NSBackingStoreBuffered
                      defer:NO];
    sheet.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    sheet.backgroundColor = kBgWindow();

    OmgServerEditorSheetController* ctrl = [[OmgServerEditorSheetController alloc] init];
    ctrl.sheetWindow = sheet;
    ctrl.hostWindow = _window;
    ctrl.isEditing = isEditing;
    ctrl.isPassRevealed = NO;
    _activeServerSheetCtrl = ctrl;

    NSView* card = makeCardView(10.0);
    [sheet.contentView addSubview:card];

    NSStackView* stack = [[NSStackView alloc] initWithFrame:NSZeroRect];
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 10;

    NSTextField* badge = makePillBadge(isEditing ? @"EDIT SERVER" : @"ADD SERVER", kAccentSoft(), kAccentColor());
    [badge.widthAnchor constraintGreaterThanOrEqualToConstant:104].active = YES;
    [badge.heightAnchor constraintEqualToConstant:20].active = YES;
    [stack addArrangedSubview:badge];

    NSTextField* titleLbl = [self makeLabel:(isEditing ? @"Edit Server Profile" : @"Add a New Server") size:16 bold:YES muted:NO];
    [stack addArrangedSubview:titleLbl];

    ctrl.kindSegment = [NSSegmentedControl segmentedControlWithLabels:@[@"Apache Guacamole", @"Direct VNC"]
                                                         trackingMode:NSSegmentSwitchTrackingSelectOne
                                                               target:ctrl
                                                               action:@selector(onKindChanged:)];
    ctrl.kindSegment.translatesAutoresizingMaskIntoConstraints = NO;
    const omg::ProfileKind startKind = existing ? existing->kind : initialKind;
    ctrl.kindSegment.selectedSegment = (startKind == omg::ProfileKind::DirectVnc) ? 1 : 0;
    [stack addArrangedSubview:ctrl.kindSegment];
    [ctrl.kindSegment.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    ctrl.errorLabel = [self makeLabel:@"" size:11 bold:NO muted:NO];
    ctrl.errorLabel.textColor = kDangerText();
    ctrl.errorLabel.hidden = YES;
    [stack addArrangedSubview:ctrl.errorLabel];

    NSTextField* lName = [self makeLabel:@"LABEL" size:10 bold:YES muted:YES];
    ctrl.editName = [[NSTextField alloc] initWithFrame:NSZeroRect];
    ctrl.editName.translatesAutoresizingMaskIntoConstraints = NO;
    ctrl.editName.placeholderString = @"e.g. Home Server";
    ctrl.editName.stringValue = existing ? toNS(existing->name) : @"";
    ctrl.editName.target = ctrl;
    ctrl.editName.action = @selector(onSave:);
    [stack addArrangedSubview:lName];
    [stack addArrangedSubview:ctrl.editName];
    [ctrl.editName.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    ctrl.lblAddr = [self makeLabel:@"SERVER URL" size:10 bold:YES muted:YES];
    ctrl.editAddr = [[NSTextField alloc] initWithFrame:NSZeroRect];
    ctrl.editAddr.translatesAutoresizingMaskIntoConstraints = NO;
    ctrl.editAddr.stringValue = existing ? toNS(existing->address) : @"";
    ctrl.editAddr.target = ctrl;
    ctrl.editAddr.action = @selector(onSave:);
    [stack addArrangedSubview:ctrl.lblAddr];
    [stack addArrangedSubview:ctrl.editAddr];
    [ctrl.editAddr.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    NSStackView* userGroup = [[NSStackView alloc] initWithFrame:NSZeroRect];
    userGroup.translatesAutoresizingMaskIntoConstraints = NO;
    userGroup.orientation = NSUserInterfaceLayoutOrientationVertical;
    userGroup.alignment = NSLayoutAttributeLeading;
    userGroup.spacing = 6;
    NSTextField* lUser = [self makeLabel:@"USERNAME" size:10 bold:YES muted:YES];
    ctrl.editUser = [[NSTextField alloc] initWithFrame:NSZeroRect];
    ctrl.editUser.translatesAutoresizingMaskIntoConstraints = NO;
    ctrl.editUser.placeholderString = @"Username";
    ctrl.editUser.stringValue = existing ? toNS(existing->username) : @"";
    ctrl.editUser.target = ctrl;
    ctrl.editUser.action = @selector(onSave:);
    [userGroup addArrangedSubview:lUser];
    [userGroup addArrangedSubview:ctrl.editUser];
    [ctrl.editUser.widthAnchor constraintEqualToAnchor:userGroup.widthAnchor].active = YES;
    ctrl.userGroup = userGroup;
    [stack addArrangedSubview:userGroup];
    [userGroup.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    ctrl.lblPass = [self makeLabel:@"PASSWORD" size:10 bold:YES muted:YES];
    [stack addArrangedSubview:ctrl.lblPass];

    NSView* passRow = [[NSView alloc] initWithFrame:NSZeroRect];
    passRow.translatesAutoresizingMaskIntoConstraints = NO;
    ctrl.editPassSecure = [[NSSecureTextField alloc] initWithFrame:NSZeroRect];
    ctrl.editPassSecure.translatesAutoresizingMaskIntoConstraints = NO;
    ctrl.editPassSecure.placeholderString = @"Password";
    ctrl.editPassSecure.stringValue = existing ? toNS(existing->password) : @"";
    ctrl.editPassSecure.target = ctrl;
    ctrl.editPassSecure.action = @selector(onSave:);

    ctrl.editPassPlain = [[NSTextField alloc] initWithFrame:NSZeroRect];
    ctrl.editPassPlain.translatesAutoresizingMaskIntoConstraints = NO;
    ctrl.editPassPlain.placeholderString = @"Password";
    ctrl.editPassPlain.hidden = YES;
    ctrl.editPassPlain.target = ctrl;
    ctrl.editPassPlain.action = @selector(onSave:);

    ctrl.btnPassToggle = [NSButton buttonWithTitle:@"Show" target:ctrl action:@selector(onTogglePass:)];
    ctrl.btnPassToggle.translatesAutoresizingMaskIntoConstraints = NO;
    ctrl.btnPassToggle.bezelStyle = NSBezelStyleRounded;

    [passRow addSubview:ctrl.editPassSecure];
    [passRow addSubview:ctrl.editPassPlain];
    [passRow addSubview:ctrl.btnPassToggle];
    [NSLayoutConstraint activateConstraints:@[
        [ctrl.editPassSecure.leadingAnchor constraintEqualToAnchor:passRow.leadingAnchor],
        [ctrl.editPassSecure.topAnchor constraintEqualToAnchor:passRow.topAnchor],
        [ctrl.editPassSecure.bottomAnchor constraintEqualToAnchor:passRow.bottomAnchor],
        [ctrl.editPassSecure.trailingAnchor constraintEqualToAnchor:ctrl.btnPassToggle.leadingAnchor constant:-6],

        [ctrl.editPassPlain.leadingAnchor constraintEqualToAnchor:ctrl.editPassSecure.leadingAnchor],
        [ctrl.editPassPlain.trailingAnchor constraintEqualToAnchor:ctrl.editPassSecure.trailingAnchor],
        [ctrl.editPassPlain.topAnchor constraintEqualToAnchor:ctrl.editPassSecure.topAnchor],
        [ctrl.editPassPlain.bottomAnchor constraintEqualToAnchor:ctrl.editPassSecure.bottomAnchor],

        [ctrl.btnPassToggle.trailingAnchor constraintEqualToAnchor:passRow.trailingAnchor],
        [ctrl.btnPassToggle.centerYAnchor constraintEqualToAnchor:ctrl.editPassSecure.centerYAnchor],
        [ctrl.btnPassToggle.widthAnchor constraintEqualToConstant:58],
    ]];
    [stack addArrangedSubview:passRow];
    [passRow.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    ctrl.chkRemember = [NSButton checkboxWithTitle:@"Remember password (encrypted vault)" target:nil action:nil];
    ctrl.chkRemember.translatesAutoresizingMaskIntoConstraints = NO;
    ctrl.chkRemember.state = (!existing || existing->rememberPassword) ? NSControlStateValueOn : NSControlStateValueOff;
    [stack addArrangedSubview:ctrl.chkRemember];

    NSButton* btnDel = [NSButton buttonWithTitle:@"Delete" target:ctrl action:@selector(onDelete:)];
    btnDel.translatesAutoresizingMaskIntoConstraints = NO;
    btnDel.bezelStyle = NSBezelStyleRounded;
    btnDel.contentTintColor = kDangerText();
    btnDel.hidden = !isEditing;

    NSButton* btnCancel = [NSButton buttonWithTitle:@"Cancel" target:ctrl action:@selector(onCancel:)];
    btnCancel.translatesAutoresizingMaskIntoConstraints = NO;
    btnCancel.bezelStyle = NSBezelStyleRounded;
    btnCancel.keyEquivalent = @"\x1b";

    ctrl.btnSave = [NSButton buttonWithTitle:@"Save & Sign In" target:ctrl action:@selector(onSave:)];
    ctrl.btnSave.translatesAutoresizingMaskIntoConstraints = NO;
    ctrl.btnSave.bezelStyle = NSBezelStyleRounded;
    ctrl.btnSave.bezelColor = kAccentColor();
    ctrl.btnSave.keyEquivalent = @"\r";

    NSView* btnRow = [[NSView alloc] initWithFrame:NSZeroRect];
    btnRow.translatesAutoresizingMaskIntoConstraints = NO;
    [btnRow addSubview:btnDel];
    [btnRow addSubview:btnCancel];
    [btnRow addSubview:ctrl.btnSave];
    [NSLayoutConstraint activateConstraints:@[
        [btnDel.leadingAnchor constraintEqualToAnchor:btnRow.leadingAnchor],
        [btnDel.centerYAnchor constraintEqualToAnchor:ctrl.btnSave.centerYAnchor],

        [ctrl.btnSave.trailingAnchor constraintEqualToAnchor:btnRow.trailingAnchor],
        [ctrl.btnSave.topAnchor constraintEqualToAnchor:btnRow.topAnchor constant:8],
        [ctrl.btnSave.bottomAnchor constraintEqualToAnchor:btnRow.bottomAnchor],
        [ctrl.btnSave.widthAnchor constraintGreaterThanOrEqualToConstant:118],

        [btnCancel.trailingAnchor constraintEqualToAnchor:ctrl.btnSave.leadingAnchor constant:-8],
        [btnCancel.centerYAnchor constraintEqualToAnchor:ctrl.btnSave.centerYAnchor],
        [btnCancel.widthAnchor constraintGreaterThanOrEqualToConstant:82],
    ]];
    [stack addArrangedSubview:btnRow];
    [btnRow.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    [ctrl applyKindUi];

    [card addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [card.topAnchor constraintEqualToAnchor:sheet.contentView.topAnchor constant:16],
        [card.bottomAnchor constraintEqualToAnchor:sheet.contentView.bottomAnchor constant:-16],
        [card.leadingAnchor constraintEqualToAnchor:sheet.contentView.leadingAnchor constant:16],
        [card.trailingAnchor constraintEqualToAnchor:sheet.contentView.trailingAnchor constant:-16],
        [card.widthAnchor constraintEqualToConstant:440],

        [stack.topAnchor constraintEqualToAnchor:card.topAnchor constant:18],
        [stack.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-18],
        [stack.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:18],
        [stack.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-18],
    ]];

    [sheet layoutIfNeeded];
    [sheet makeFirstResponder:(isEditing ? ctrl.editName : ctrl.editAddr)];

    __weak OmgAppDelegate* weakSelf = self;
    [_window beginSheet:sheet completionHandler:^(NSModalResponse returnCode) {
        __strong OmgAppDelegate* s = weakSelf;
        omg::ServerProfile saved;
        const BOOL didSave = (returnCode == OmgServerEditorResponseSave);
        const BOOL didDelete = (returnCode == OmgServerEditorResponseDelete);
        if (didSave) {
            const omg::ProfileKind kind = (ctrl.kindSegment.selectedSegment == 1)
                ? omg::ProfileKind::DirectVnc
                : omg::ProfileKind::Guacamole;
            const std::string addr = omg::trim(fromNS(ctrl.editAddr.stringValue));
            saved.id = editId.empty() ? generateId() : editId;
            saved.kind = kind;
            saved.name = omg::trim(fromNS(ctrl.editName.stringValue));
            if (saved.name.empty()) saved.name = addr;
            saved.address = addr;
            saved.username = (kind == omg::ProfileKind::DirectVnc) ? "" : omg::trim(fromNS(ctrl.editUser.stringValue));
            saved.password = fromNS([ctrl currentPassword]);
            saved.rememberPassword = (ctrl.chkRemember.state == NSControlStateValueOn);
        }
        [ctrl wipeSecrets];
        if (s && s->_activeServerSheetCtrl == ctrl) {
            s->_activeServerSheetCtrl = nil;
        }
        if (!s) {
            omg::secureWipeString(saved.password);
            return;
        }
        if (didDelete && !editId.empty()) {
            [s deleteProfileById:editId];
            return;
        }
        if (didSave) {
            const std::string id = saved.id;
            const std::string savedName = saved.name;
            const omg::ProfileKind kind = saved.kind;
            s->_config.upsertProfile(saved);
            omg::secureWipeString(saved.password);
            s->_config.saveVault();

            if (s->_activeAuthProfileId == id) {
                s->_activeAuthProfileId.clear();
                s->_allConns.clear();
                s->_filteredConns.clear();
            }
            if (s->_lastSignInErrorProfileId == id) {
                s->_lastSignInErrorProfileId.clear();
                s->_lastSignInError.clear();
            }

            [s syncLauncherContentView];
            [s reloadProfileTable];
            [s selectProfileById:id autoLoad:NO];

            if (kind == omg::ProfileKind::DirectVnc) {
                if (!isEditing) {
                    if (const omg::ServerProfile* p = s->_config.findProfile(id)) {
                        [s startDirectVnc:*p];
                    }
                } else {
                    [s setStatus:("Saved changes to '" + savedName + "'.") isError:NO];
                }
            } else {
                [s startSignInForProfile:id extraFields:{} allowHttpFallback:NO promptIfMissing:NO];
            }
        }
    }];
}

- (void)onOpenSettings:(id)sender
{
    (void)sender;
    if (_activeSheetCtrl || _activeServerSheetCtrl || _activeSettingsSheetCtrl) return;
    NSWindow* sheet = [[NSWindow alloc]
        initWithContentRect:NSMakeRect(0, 0, 500, 440)
                  styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable)
                    backing:NSBackingStoreBuffered
                      defer:NO];
    sheet.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    sheet.backgroundColor = kBgWindow();

    OmgSettingsSheetController* ctrl = [[OmgSettingsSheetController alloc] init];
    ctrl.sheetWindow = sheet;
    ctrl.hostWindow = _window;
    _activeSettingsSheetCtrl = ctrl;

    __weak OmgAppDelegate* weakSelf = self;
    ctrl.onSpeedToggle = ^(BOOL enabled) {
        __strong OmgAppDelegate* s = weakSelf;
        if (!s) return;
        s->_config.prefs().speedMode = enabled ? true : false;
        s->_config.saveVault();
        if (s->_session) s->_session->setSpeedMode(s->_config.prefs().speedMode);
        [s updateSessionToolbar];
    };
    ctrl.onCasChanged = ^(int level) {
        __strong OmgAppDelegate* s = weakSelf;
        if (!s) return;
        s->_config.prefs().casSharpness = std::clamp(level, 0, 2);
        s->_config.saveVault();
        [s updateSessionToolbar];
    };
    ctrl.onFitToggle = ^(BOOL enabled) {
        __strong OmgAppDelegate* s = weakSelf;
        if (!s) return;
        s->_config.prefs().scaleFit = enabled ? true : false;
        s->_config.saveVault();
        [s updateSessionToolbar];
    };
    ctrl.onClipToggle = ^(BOOL enabled) {
        __strong OmgAppDelegate* s = weakSelf;
        if (!s) return;
        s->_config.prefs().syncClipboard = enabled ? true : false;
        s->_config.saveVault();
    };
    ctrl.onSwapCmdToggle = ^(BOOL enabled) {
        __strong OmgAppDelegate* s = weakSelf;
        if (!s) return;
        s->_config.prefs().macSwapCmdCtrl = enabled ? true : false;
        s->_config.saveVault();
        [s updateSessionToolbar];
    };

    NSView* card = makeCardView(10.0);
    [sheet.contentView addSubview:card];

    NSStackView* stack = [[NSStackView alloc] initWithFrame:NSZeroRect];
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 10;

    NSTextField* badge = makePillBadge(@"SETTINGS", kAccentSoft(), kAccentColor());
    [badge.widthAnchor constraintGreaterThanOrEqualToConstant:80].active = YES;
    [badge.heightAnchor constraintEqualToConstant:20].active = YES;
    [stack addArrangedSubview:badge];

    NSTextField* titleLbl = [self makeLabel:@"Settings & Servers" size:16 bold:YES muted:NO];
    [stack addArrangedSubview:titleLbl];

    // ---- Section 1: Servers ----
    NSTextField* secServers = [self makeLabel:@"SERVERS" size:10 bold:YES muted:NO];
    secServers.textColor = kAccentColor();
    [stack addArrangedSubview:secServers];

    const omg::ServerProfile* sel = _config.findProfile(_selectedProfileId);
    const std::string selName = sel ? (sel->name.empty() ? sel->address : sel->name) : "";
    std::string srvSummary;
    if (_config.profiles().empty()) {
        srvSummary = "No servers configured yet.";
    } else {
        srvSummary = std::to_string(_config.profiles().size())
            + (_config.profiles().size() == 1 ? " saved server" : " saved servers");
        if (!selName.empty()) srvSummary += "   ·   Selected: " + selName;
    }
    NSTextField* srvInfo = [self makeLabel:toNS(srvSummary) size:12 bold:NO muted:YES];
    [stack addArrangedSubview:srvInfo];

    NSButton* bAdd = [NSButton buttonWithTitle:@"+ Add Server" target:ctrl action:@selector(onAddServer:)];
    bAdd.bezelStyle = NSBezelStyleRounded;
    bAdd.bezelColor = kAccentColor();
    NSButton* bEdit = [NSButton buttonWithTitle:@"Edit Selected" target:ctrl action:@selector(onEditServer:)];
    bEdit.bezelStyle = NSBezelStyleRounded;
    bEdit.enabled = (sel != nullptr);
    NSButton* bDel = [NSButton buttonWithTitle:@"Delete Selected" target:ctrl action:@selector(onDeleteServer:)];
    bDel.bezelStyle = NSBezelStyleRounded;
    bDel.contentTintColor = kDangerText();
    bDel.enabled = (sel != nullptr);

    NSStackView* srvRow = [NSStackView stackViewWithViews:@[bAdd, bEdit, bDel]];
    srvRow.translatesAutoresizingMaskIntoConstraints = NO;
    srvRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    srvRow.distribution = NSStackViewDistributionFillEqually;
    srvRow.spacing = 8;
    [stack addArrangedSubview:srvRow];
    [srvRow.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    NSView* div1 = makeDividerView();
    [stack addArrangedSubview:div1];
    [div1.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    // ---- Section 2: Session Defaults ----
    NSTextField* secDef = [self makeLabel:@"SESSION DEFAULTS" size:10 bold:YES muted:NO];
    secDef.textColor = kAccentColor();
    [stack addArrangedSubview:secDef];

    const auto& prefs = _config.prefs();
    NSButton* chkSpeed = [NSButton checkboxWithTitle:@"Speed Mode (fast JPEG/PNG + Lossless Text Settle)" target:ctrl action:@selector(onSpeedChanged:)];
    chkSpeed.state = prefs.speedMode ? NSControlStateValueOn : NSControlStateValueOff;
    [stack addArrangedSubview:chkSpeed];

    NSView* casRow = [[NSView alloc] initWithFrame:NSZeroRect];
    casRow.translatesAutoresizingMaskIntoConstraints = NO;
    NSTextField* casLbl = [self makeLabel:@"CAS Sharpening" size:12 bold:NO muted:NO];
    NSSegmentedControl* casSeg = [NSSegmentedControl segmentedControlWithLabels:@[@"Off", @"Crisp", @"Max"]
                                                                   trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                         target:ctrl
                                                                         action:@selector(onCasSegment:)];
    casSeg.translatesAutoresizingMaskIntoConstraints = NO;
    casSeg.selectedSegment = std::clamp(prefs.casSharpness, 0, 2);
    [casRow addSubview:casLbl];
    [casRow addSubview:casSeg];
    [NSLayoutConstraint activateConstraints:@[
        [casLbl.leadingAnchor constraintEqualToAnchor:casRow.leadingAnchor],
        [casLbl.centerYAnchor constraintEqualToAnchor:casSeg.centerYAnchor],
        [casSeg.trailingAnchor constraintEqualToAnchor:casRow.trailingAnchor],
        [casSeg.topAnchor constraintEqualToAnchor:casRow.topAnchor],
        [casSeg.bottomAnchor constraintEqualToAnchor:casRow.bottomAnchor],
        [casSeg.widthAnchor constraintEqualToConstant:210],
    ]];
    [stack addArrangedSubview:casRow];
    [casRow.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    NSButton* chkFit = [NSButton checkboxWithTitle:@"Fit to Window (aspect-preserving)" target:ctrl action:@selector(onFitChanged:)];
    chkFit.state = prefs.scaleFit ? NSControlStateValueOn : NSControlStateValueOff;
    [stack addArrangedSubview:chkFit];

    NSButton* chkClip = [NSButton checkboxWithTitle:@"Clipboard Sync (bidirectional text)" target:ctrl action:@selector(onClipChanged:)];
    chkClip.state = prefs.syncClipboard ? NSControlStateValueOn : NSControlStateValueOff;
    [stack addArrangedSubview:chkClip];

    NSButton* chkSwap = [NSButton checkboxWithTitle:@"Swap Cmd → Ctrl (Windows / Linux shortcuts)" target:ctrl action:@selector(onSwapCmdChanged:)];
    chkSwap.state = prefs.macSwapCmdCtrl ? NSControlStateValueOn : NSControlStateValueOff;
    [stack addArrangedSubview:chkSwap];

    NSView* div2 = makeDividerView();
    [stack addArrangedSubview:div2];
    [div2.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    // ---- Section 3: Tools & Security ----
    NSTextField* secTools = [self makeLabel:@"TOOLS & SECURITY" size:10 bold:YES muted:NO];
    secTools.textColor = kAccentColor();
    [stack addArrangedSubview:secTools];

    NSTextField* vaultLbl = [self makeLabel:toNS("Storage: " + _config.storageLabel()) size:11 bold:NO muted:YES];
    [stack addArrangedSubview:vaultLbl];

    NSButton* bLog = [NSButton buttonWithTitle:@"Open Diagnostics Log" target:ctrl action:@selector(onOpenLog:)];
    bLog.bezelStyle = NSBezelStyleRounded;
    NSButton* bClear = [NSButton buttonWithTitle:@"Clear All Saved Data" target:ctrl action:@selector(onClearAll:)];
    bClear.bezelStyle = NSBezelStyleRounded;
    bClear.contentTintColor = kDangerText();

    NSStackView* toolRow = [NSStackView stackViewWithViews:@[bLog, bClear]];
    toolRow.translatesAutoresizingMaskIntoConstraints = NO;
    toolRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    toolRow.distribution = NSStackViewDistributionFillEqually;
    toolRow.spacing = 8;
    [stack addArrangedSubview:toolRow];
    [toolRow.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    // Done button
    NSButton* bDone = [NSButton buttonWithTitle:@"Done" target:ctrl action:@selector(onDone:)];
    bDone.translatesAutoresizingMaskIntoConstraints = NO;
    bDone.bezelStyle = NSBezelStyleRounded;
    bDone.bezelColor = kAccentColor();
    bDone.keyEquivalent = @"\x1b";

    NSView* doneRow = [[NSView alloc] initWithFrame:NSZeroRect];
    doneRow.translatesAutoresizingMaskIntoConstraints = NO;
    [doneRow addSubview:bDone];
    [NSLayoutConstraint activateConstraints:@[
        [bDone.trailingAnchor constraintEqualToAnchor:doneRow.trailingAnchor],
        [bDone.topAnchor constraintEqualToAnchor:doneRow.topAnchor constant:8],
        [bDone.bottomAnchor constraintEqualToAnchor:doneRow.bottomAnchor],
        [bDone.widthAnchor constraintGreaterThanOrEqualToConstant:96],
    ]];
    [stack addArrangedSubview:doneRow];
    [doneRow.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;

    [card addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [card.topAnchor constraintEqualToAnchor:sheet.contentView.topAnchor constant:16],
        [card.bottomAnchor constraintEqualToAnchor:sheet.contentView.bottomAnchor constant:-16],
        [card.leadingAnchor constraintEqualToAnchor:sheet.contentView.leadingAnchor constant:16],
        [card.trailingAnchor constraintEqualToAnchor:sheet.contentView.trailingAnchor constant:-16],
        [card.widthAnchor constraintEqualToConstant:464],

        [stack.topAnchor constraintEqualToAnchor:card.topAnchor constant:18],
        [stack.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-18],
        [stack.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:18],
        [stack.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-18],
    ]];

    [sheet layoutIfNeeded];

    [_window beginSheet:sheet completionHandler:^(NSModalResponse returnCode) {
        __strong OmgAppDelegate* s = weakSelf;
        if (s && s->_activeSettingsSheetCtrl == ctrl) {
            s->_activeSettingsSheetCtrl = nil;
        }
        if (!s) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong OmgAppDelegate* ms = weakSelf;
            if (!ms) return;
            switch (static_cast<OmgSettingsResponse>(returnCode)) {
            case OmgSettingsResponseAddServer:
                [ms presentServerEditorSheetForProfile:nullptr initialKind:omg::ProfileKind::Guacamole];
                break;
            case OmgSettingsResponseEditServer:
                if (const omg::ServerProfile* p = ms->_config.findProfile(ms->_selectedProfileId)) {
                    [ms presentServerEditorSheetForProfile:p initialKind:p->kind];
                }
                break;
            case OmgSettingsResponseDeleteServer:
                if (!ms->_selectedProfileId.empty()) {
                    [ms deleteProfileById:ms->_selectedProfileId];
                }
                break;
            case OmgSettingsResponseOpenLog:
                [ms onOpenDiagnostics:nil];
                break;
            case OmgSettingsResponseClearAll:
                [ms clearAllSavedData];
                break;
            case OmgSettingsResponseClose:
            default:
                break;
            }
        });
    }];
}

// ============================================================================
// Onboarding & Launcher State Transitions
// ============================================================================

- (void)syncLauncherContentView
{
    if (_window.contentView == _sessionView) return;
    NSView* target = _config.profiles().empty() ? _onboardingView : _launcherView;
    if (_window.contentView != target) {
        target.frame = _window.contentView.bounds;
        _window.contentView = target;
    }
    _window.title = @"OpenMobileGuac Desktop";
}

- (void)setStatus:(const std::string&)text isError:(BOOL)isError
{
    if (_lblStatus) {
        _lblStatus.stringValue = toNS(text);
        _lblStatus.textColor = isError ? kDangerText() : kTextMuted();
    }
    if (_obStatus) {
        _obStatus.stringValue = toNS(text);
        _obStatus.textColor = isError ? kDangerText() : kTextMuted();
    }
}

- (void)applyOnboardingKindUi
{
    const BOOL isVnc = (_obKindSegment.selectedSegment == 1);
    _obLblAddr.stringValue = isVnc ? @"VNC HOST & PORT" : @"SERVER URL";
    _obEditAddr.placeholderString = isVnc ? @"e.g. 192.168.1.50:5900" : @"e.g. home.example.ts.net:8459";
    _obUserGroup.hidden = isVnc;
    _obLblPass.stringValue = isVnc ? @"VNC PASSWORD (OPTIONAL)" : @"PASSWORD";
    _obBtnPrimary.title = isVnc ? @"Save & Connect" : @"Save & Sign In";
}

- (void)onOnboardingKindChanged:(id)sender
{
    (void)sender;
    [self applyOnboardingKindUi];
}

- (void)onOnboardingTogglePass:(id)sender
{
    (void)sender;
    if (_obPassRevealed) {
        _obEditPassSecure.stringValue = _obEditPassPlain.stringValue ?: @"";
        _obEditPassPlain.stringValue = @"";
        _obEditPassPlain.hidden = YES;
        _obEditPassSecure.hidden = NO;
        _obPassRevealed = NO;
        _obBtnPassToggle.title = @"Show";
        [_window makeFirstResponder:_obEditPassSecure];
    } else {
        _obEditPassPlain.stringValue = _obEditPassSecure.stringValue ?: @"";
        _obEditPassSecure.stringValue = @"";
        _obEditPassSecure.hidden = YES;
        _obEditPassPlain.hidden = NO;
        _obPassRevealed = YES;
        _obBtnPassToggle.title = @"Hide";
        [_window makeFirstResponder:_obEditPassPlain];
    }
}

- (void)onSubmitOnboarding:(id)sender
{
    (void)sender;
    const BOOL isVnc = (_obKindSegment.selectedSegment == 1);
    const std::string addr = omg::trim(fromNS(_obEditAddr.stringValue));
    if (addr.empty()) {
        [self setStatus:(isVnc ? "Please enter a VNC host and port (e.g. 192.168.1.50:5900)."
                               : "Please enter your Apache Guacamole server URL.")
                isError:YES];
        [_window makeFirstResponder:_obEditAddr];
        return;
    }

    omg::ServerProfile p;
    p.id = generateId();
    p.kind = isVnc ? omg::ProfileKind::DirectVnc : omg::ProfileKind::Guacamole;
    p.name = omg::trim(fromNS(_obEditName.stringValue));
    if (p.name.empty()) p.name = addr;
    p.address = addr;
    p.username = isVnc ? "" : omg::trim(fromNS(_obEditUser.stringValue));
    p.password = fromNS(_obPassRevealed ? _obEditPassPlain.stringValue : _obEditPassSecure.stringValue);
    p.rememberPassword = (_obChkRemember.state == NSControlStateValueOn);

    const std::string newId = p.id;
    const omg::ProfileKind newKind = p.kind;
    _config.upsertProfile(p);
    omg::secureWipeString(p.password);
    _config.saveVault();

    // Clear onboarding fields
    _obEditName.stringValue = @"";
    _obEditAddr.stringValue = @"";
    _obEditUser.stringValue = @"";
    _obEditPassSecure.stringValue = @"";
    _obEditPassPlain.stringValue = @"";
    _obEditPassPlain.hidden = YES;
    _obEditPassSecure.hidden = NO;
    _obPassRevealed = NO;
    _obBtnPassToggle.title = @"Show";
    _obStatus.stringValue = @"";

    [self syncLauncherContentView];
    [self reloadProfileTable];
    [self selectProfileById:newId autoLoad:NO];

    if (newKind == omg::ProfileKind::DirectVnc) {
        if (const omg::ServerProfile* saved = _config.findProfile(newId)) {
            [self startDirectVnc:*saved];
        }
    } else {
        [self startSignInForProfile:newId extraFields:{} allowHttpFallback:NO promptIfMissing:NO];
    }
}

- (void)reloadProfileTable
{
    _suppressProfileSel = YES;
    [_profileTable reloadData];
    const auto& profiles = _config.profiles();
    for (size_t i = 0; i < profiles.size(); ++i) {
        if (profiles[i].id == _selectedProfileId) {
            [_profileTable selectRowIndexes:[NSIndexSet indexSetWithIndex:static_cast<NSUInteger>(i)] byExtendingSelection:NO];
            break;
        }
    }
    _suppressProfileSel = NO;
}

- (void)selectProfileById:(const std::string&)profileId autoLoad:(BOOL)autoLoad
{
    const omg::ServerProfile* p = _config.findProfile(profileId);
    if (!p) {
        _selectedProfileId.clear();
        [self updateRightPane];
        return;
    }

    const bool changed = (_selectedProfileId != p->id);
    _selectedProfileId = p->id;

    _suppressProfileSel = YES;
    const auto& profiles = _config.profiles();
    for (size_t i = 0; i < profiles.size(); ++i) {
        if (profiles[i].id == _selectedProfileId) {
            [_profileTable selectRowIndexes:[NSIndexSet indexSetWithIndex:static_cast<NSUInteger>(i)] byExtendingSelection:NO];
            break;
        }
    }
    _suppressProfileSel = NO;

    if (p->kind == omg::ProfileKind::DirectVnc) {
        _queuedSignInProfileId.clear();
        [self updateRightPane];
        [self setStatus:"Direct VNC host selected — click Connect Now or double-click the server." isError:NO];
        return;
    }

    const bool alreadySignedInHere = (_activeAuthProfileId == p->id && !_activeAuth.authToken.empty());
    if (!alreadySignedInHere) {
        if (changed) {
            _editFilter.stringValue = @"";
        }
        _allConns.clear();
        _filteredConns.clear();
        [_connTable reloadData];
    } else {
        [self applyConnectionFilter];
    }

    [self updateRightPane];

    if (autoLoad && !alreadySignedInHere) {
        if (p->rememberPassword || !p->password.empty()) {
            [self startSignInForProfile:p->id extraFields:{} allowHttpFallback:NO promptIfMissing:NO];
        } else {
            [self setStatus:("Sign-in required for '" + p->name + "' — click Sign In or Edit.") isError:NO];
        }
    }
}

- (void)updateRightPane
{
    const omg::ServerProfile* p = _config.findProfile(_selectedProfileId);
    if (!p) {
        _rightGuacContainer.hidden = YES;
        _rightVncContainer.hidden = YES;
        return;
    }

    const bool isVnc = (p->kind == omg::ProfileKind::DirectVnc);
    const std::string displayName = p->name.empty() ? p->address : p->name;
    _rightTitle.stringValue = toNS(displayName);

    std::string subLine = p->address;
    if (!isVnc && !p->username.empty()) {
        subLine += "   ·   " + p->username;
    }
    _rightAddr.stringValue = toNS(subLine);

    _rightProtoPill.stringValue = isVnc ? @"VNC" : @"GUAC";
    _rightProtoPill.textColor = isVnc ? kSkyText() : kAccentColor();
    _rightProtoPill.layer.backgroundColor = (isVnc ? kSkySoft() : kAccentSoft()).CGColor;
    _rightProtoPill.layer.borderColor = (isVnc ? kSkyText() : kAccentColor()).CGColor;

    if (isVnc) {
        _editFilter.hidden = YES;
        if (_filterWidthConstraint) _filterWidthConstraint.constant = 0;
        _btnRightRefresh.title = @"Connect";
        _btnRightRefresh.enabled = YES;
        _rightGuacContainer.hidden = YES;
        _rightVncContainer.hidden = NO;
        _vncHeroTitle.stringValue = toNS(displayName);
        _vncHeroAddr.stringValue = toNS(p->address);
    } else {
        const bool isSignedIn = (_activeAuthProfileId == p->id && !_activeAuth.authToken.empty());
        const bool isSigningIn = (_authInProgress && _authInProgressProfileId == p->id)
            || (_queuedSignInProfileId == p->id);
        _editFilter.hidden = NO;
        if (_filterWidthConstraint) _filterWidthConstraint.constant = 190;
        _btnRightRefresh.title = isSignedIn ? @"Refresh" : @"Sign In";
        _btnRightRefresh.enabled = !isSigningIn;
        _rightVncContainer.hidden = YES;
        _rightGuacContainer.hidden = NO;

        const bool hasConns = isSignedIn && !_filteredConns.empty();
        _connScroll.hidden = !hasConns;
        _lblConnsEmpty.hidden = hasConns;
        _btnOpenConn.enabled = hasConns;

        if (!hasConns) {
            if (isSigningIn) {
                _lblConnsEmpty.stringValue = toNS("Signing in to " + displayName + "...");
            } else if (!isSignedIn) {
                if (_lastSignInErrorProfileId == p->id && !_lastSignInError.empty()) {
                    _lblConnsEmpty.stringValue = toNS(
                        "Could not load connections: " + _lastSignInError
                        + "\n\nClick Sign In to retry or Edit to check server settings.");
                } else if (!p->rememberPassword && p->password.empty()) {
                    _lblConnsEmpty.stringValue = @"Sign-in required — click Edit or Sign In";
                } else {
                    _lblConnsEmpty.stringValue = toNS("Click Sign In to load remote connections from " + displayName + ".");
                }
            } else if (_allConns.empty()) {
                _lblConnsEmpty.stringValue = @"Signed in — no remote connections found on this Guacamole server.";
            } else {
                _lblConnsEmpty.stringValue = @"No connections match your filter.";
            }
        }
    }
}

- (void)onAddServer:(id)sender
{
    (void)sender;
    if (_activeSheetCtrl || _activeServerSheetCtrl || _activeSettingsSheetCtrl) return;
    [self presentServerEditorSheetForProfile:nullptr initialKind:omg::ProfileKind::Guacamole];
}

- (void)onEditSelectedServer:(id)sender
{
    (void)sender;
    if (_activeSheetCtrl || _activeServerSheetCtrl || _activeSettingsSheetCtrl) return;
    if (const omg::ServerProfile* p = _config.findProfile(_selectedProfileId)) {
        [self presentServerEditorSheetForProfile:p initialKind:p->kind];
    }
}

- (void)onRightPrimaryAction:(id)sender
{
    (void)sender;
    const omg::ServerProfile* p = _config.findProfile(_selectedProfileId);
    if (!p) return;
    if (p->kind == omg::ProfileKind::DirectVnc) {
        [self startDirectVnc:*p];
    } else {
        [self startSignInForProfile:p->id extraFields:{} allowHttpFallback:NO promptIfMissing:YES];
    }
}

- (void)onConnectVncSelected:(id)sender
{
    (void)sender;
    if (const omg::ServerProfile* p = _config.findProfile(_selectedProfileId)) {
        if (p->kind == omg::ProfileKind::DirectVnc) {
            [self startDirectVnc:*p];
        }
    }
}

- (void)onProfileDoubleClick:(id)sender
{
    (void)sender;
    const NSInteger row = _profileTable.selectedRow;
    if (row < 0 || static_cast<size_t>(row) >= _config.profiles().size()) return;
    const auto& p = _config.profiles()[static_cast<size_t>(row)];
    _selectedProfileId = p.id;
    if (p.kind == omg::ProfileKind::DirectVnc) {
        [self startDirectVnc:p];
    } else {
        [self startSignInForProfile:p.id extraFields:{} allowHttpFallback:NO promptIfMissing:YES];
    }
}

- (void)deleteProfileById:(const std::string&)profileId
{
    if (profileId.empty()) return;
    const omg::ServerProfile* p = _config.findProfile(profileId);
    const std::string label = p ? (p->name.empty() ? p->address : p->name) : profileId;

    NSAlert* confirm = [[NSAlert alloc] init];
    confirm.alertStyle = NSAlertStyleWarning;
    confirm.messageText = @"Delete Saved Server?";
    confirm.informativeText = toNS("Remove '" + label + "' and its saved credentials from your encrypted OS vault?");
    [confirm addButtonWithTitle:@"Cancel"];
    [confirm addButtonWithTitle:@"Delete"];
    if ([confirm runModal] != NSAlertSecondButtonReturn) return;

    if (_activeAuthProfileId == profileId) {
        if (!_activeAuth.authToken.empty() && !_activeAuth.baseUrl.empty()) {
            omg::guacLogout(_http, _activeAuth);
        }
        omg::secureWipeString(_activeAuth.authToken);
        _activeAuth = {};
        _activeAuthProfileId.clear();
        _allConns.clear();
        _filteredConns.clear();
    }
    if (_queuedSignInProfileId == profileId) _queuedSignInProfileId.clear();
    if (_lastSignInErrorProfileId == profileId) {
        _lastSignInErrorProfileId.clear();
        _lastSignInError.clear();
    }

    _config.removeProfile(profileId);
    _config.saveVault();
    _selectedProfileId.clear();
    [self reloadProfileTable];

    if (_config.profiles().empty()) {
        [self syncLauncherContentView];
        [self applyOnboardingKindUi];
        [self setStatus:("Removed server '" + label + "'.") isError:NO];
        [_window makeFirstResponder:_obEditAddr];
    } else {
        [self selectProfileById:_config.profiles()[0].id autoLoad:YES];
        [self setStatus:("Removed server '" + label + "'.") isError:NO];
    }
}

- (void)clearAllSavedData
{
    NSAlert* confirm = [[NSAlert alloc] init];
    confirm.alertStyle = NSAlertStyleCritical;
    confirm.messageText = @"Clear All Saved Data?";
    confirm.informativeText = @"This permanently deletes all saved servers, encrypted passwords, remembered connection credentials, and pinned TLS certificates from your Keychain vault, and returns to first-run setup.";
    [confirm addButtonWithTitle:@"Cancel"];
    [confirm addButtonWithTitle:@"Clear All Data"];
    if ([confirm runModal] != NSAlertSecondButtonReturn) return;

    [self stopActiveSession];
    if (!_activeAuth.authToken.empty() && !_activeAuth.baseUrl.empty()) {
        omg::guacLogout(_http, _activeAuth);
    }
    omg::secureWipeString(_activeAuth.authToken);
    _activeAuth = {};
    _activeAuthProfileId.clear();
    _queuedSignInProfileId.clear();
    _lastSignInErrorProfileId.clear();
    _lastSignInError.clear();
    _selectedProfileId.clear();
    _allConns.clear();
    _filteredConns.clear();

    const int keepW = _config.prefs().windowWidth;
    const int keepH = _config.prefs().windowHeight;

    std::vector<std::string> ids;
    ids.reserve(_config.profiles().size());
    for (const auto& p : _config.profiles()) ids.push_back(p.id);
    for (const auto& id : ids) _config.removeProfile(id);

    if (_config.usingOsVault()) {
        if (auto emptySealed = omg::sealVaultBlob("{\"version\":2,\"profiles\":[],\"tlsPins\":{}}")) {
            if (omg::saveOsVaultBlob(emptySealed->data(), emptySealed->size())) {
                _config.loadVault();
            }
        }
    }
    _config.prefs() = omg::AppPreferences{};
    _config.prefs().windowWidth = keepW;
    _config.prefs().windowHeight = keepH;
    _config.saveVault();

    omg::diagLog().info("vault", "Cleared all saved servers, credentials, and TLS pins");
    [self reloadProfileTable];
    [self syncLauncherContentView];
    [self applyOnboardingKindUi];
    [self setStatus:"All saved data cleared." isError:NO];
    [_window makeFirstResponder:_obEditAddr];
}

// ============================================================================
// Guacamole Async Sign-In
// ============================================================================

- (void)startSignInForProfile:(const std::string&)profileId
                  extraFields:(const std::vector<std::pair<std::string, std::string>>&)extraFields
            allowHttpFallback:(BOOL)allowHttpFallback
              promptIfMissing:(BOOL)promptIfMissing
{
    omg::ServerProfile* p = _config.findProfile(profileId);
    if (!p || p->kind != omg::ProfileKind::Guacamole) return;

    if (_authInProgress) {
        if (_authInProgressProfileId != profileId) {
            _queuedSignInProfileId = profileId;
            [self updateRightPane];
        }
        return;
    }

    if (promptIfMissing && !p->rememberPassword && p->password.empty()) {
        omg::CredentialFieldSpec pwSpec;
        pwSpec.name = "password";
        pwSpec.label = "Password";
        pwSpec.secret = true;
        pwSpec.multiline = false;
        const std::string pid = p->id;
        const std::string heading = p->name.empty() ? p->address : p->name;
        const std::string sub = "Enter the password for " + (p->username.empty() ? p->address : p->username) + ".";
        __weak OmgAppDelegate* weakSelf = self;
        [self presentCredentialSheetWithBadge:@"SERVER SIGN-IN"
                                      heading:toNS(heading)
                                     subtitle:toNS(sub)
                                  errorBanner:nil
                                 primaryLabel:@"Sign In"
                                        specs:{pwSpec}
                                 showRemember:YES
                                   completion:^(BOOL accepted, BOOL remember, std::vector<std::pair<std::string, std::string>> vals) {
                                       __strong OmgAppDelegate* s = weakSelf;
                                       if (!s || !accepted || vals.empty()) {
                                           for (auto& kv : vals) omg::secureWipeString(kv.second);
                                           return;
                                       }
                                       if (omg::ServerProfile* prof = s->_config.findProfile(pid)) {
                                           prof->password = vals[0].second;
                                           if (remember) {
                                               prof->rememberPassword = true;
                                               s->_config.saveVault();
                                           }
                                       }
                                       for (auto& kv : vals) omg::secureWipeString(kv.second);
                                       [s startSignInForProfile:pid extraFields:{} allowHttpFallback:NO promptIfMissing:NO];
                                   }];
        return;
    }

    if (_authThread.joinable()) {
        _authThread.join();
    }

    _authInProgress = YES;
    _authInProgressProfileId = profileId;
    _queuedSignInProfileId.clear();
    if (_lastSignInErrorProfileId == profileId) {
        _lastSignInErrorProfileId.clear();
        _lastSignInError.clear();
    }

    omg::GuacAuthSession prevAuth = std::move(_activeAuth);
    _activeAuth = {};
    _activeAuthProfileId.clear();

    omg::ServerProfile snap = *p;
    auto extraCopy = extraFields;
    const bool allowHttp = allowHttpFallback ? true : false;
    [self setStatus:("Signing in to " + snap.address + "...") isError:NO];
    [self updateRightPane];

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

        const std::string resProfileId = snap.id;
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
            ms->_authInProgressProfileId.clear();

            if (resProfileId != ms->_selectedProfileId) {
                omg::GuacAuthSession staleAuth = auth;
                omg::secureWipeString(staleAuth.authToken);
                if (!ms->_queuedSignInProfileId.empty() && ms->_queuedSignInProfileId == ms->_selectedProfileId) {
                    const std::string nextId = ms->_queuedSignInProfileId;
                    ms->_queuedSignInProfileId.clear();
                    [ms startSignInForProfile:nextId extraFields:{} allowHttpFallback:NO promptIfMissing:NO];
                } else {
                    [ms updateRightPane];
                }
                return;
            }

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
                        [ms startSignInForProfile:resProfileId extraFields:extraCopy allowHttpFallback:YES promptIfMissing:NO];
                        return;
                    }
                    ms->_lastSignInErrorProfileId = resProfileId;
                    ms->_lastSignInError = "Sign-in cancelled (HTTPS unavailable).";
                    [ms setStatus:ms->_lastSignInError isError:YES];
                    [ms updateRightPane];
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
                                                         [inner startSignInForProfile:resProfileId extraFields:vals allowHttpFallback:(allowHttp ? YES : NO) promptIfMissing:NO];
                                                     } else {
                                                         inner->_lastSignInErrorProfileId = resProfileId;
                                                         inner->_lastSignInError = "Two-factor verification cancelled.";
                                                         [inner setStatus:inner->_lastSignInError isError:YES];
                                                         [inner updateRightPane];
                                                     }
                                                     for (auto& kv : vals) omg::secureWipeString(kv.second);
                                                 }];
                        return;
                    }
                }
                ms->_lastSignInErrorProfileId = resProfileId;
                ms->_lastSignInError = err;
                [ms setStatus:("Sign-in error: " + err) isError:YES];
                [ms updateRightPane];
                return;
            }
            omg::secureWipeString(ms->_activeAuth.authToken);
            ms->_activeAuth = auth;
            ms->_activeAuthProfileId = resProfileId;
            ms->_lastSignInErrorProfileId.clear();
            ms->_lastSignInError.clear();
            ms->_allConns = conns;
            [ms applyConnectionFilter];
            [ms updateRightPane];
            [ms setStatus:("Signed in as " + ms->_activeAuth.username + " — double-click a connection or press Return to open.") isError:NO];
        });
        for (auto& kv : extraCopy) omg::secureWipeString(kv.second);
    });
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
    [self updateRightPane];
}

// ============================================================================
// Session Lifecycle, Generation Guard, `required` Handling & Overlay
// ============================================================================

- (void)updateSessionToolbar
{
    const auto& p = _config.prefs();
    if (_btnSpeed) _btnSpeed.title = p.speedMode ? @"Speed" : @"Quality";
    if (_btnCas) _btnCas.title = p.casSharpness == 2 ? @"CAS: Max" : (p.casSharpness == 1 ? @"CAS: Crisp" : @"CAS: Off");
    if (_btnSwapCmd) _btnSwapCmd.title = p.macSwapCmdCtrl ? @"Cmd→Ctrl: On" : @"Cmd→Ctrl: Off";
    if (_btnScale) _btnScale.title = p.scaleFit ? @"Fit" : @"1:1";
    if (_pillUnencrypted) _pillUnencrypted.hidden = !_sessionUnencrypted;
    if (_metalView) {
        _metalView.casLevel = p.casSharpness;
        _metalView.scaleFit = p.scaleFit;
        _metalView.swapCmdCtrl = p.macSwapCmdCtrl;
        _metalView.needsDisplay = YES;
    }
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

- (void)stopActiveSession
{
    ++_sessionGen;
    _activeSessionGen.store(_sessionGen, std::memory_order_release);
    [self clearStagedRememberParams];

    {
        std::lock_guard<std::mutex> lk(_tlsMu);
        _tlsAbort = true;
        ++_tlsPromptSeq;
        _tlsAccepted = false;
        _tlsDone = true;
        _tlsRequestActive = false;
    }
    _tlsCv.notify_all();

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
                    // Attach _metalView.session strictly once Connected!
                    if (ms->_sessionState == omg::SessionState::Connected) {
                        ms->_metalView.session = ms->_session.get();
                    }
                    ms->_lastRequiredError.clear();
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
            if (ms->_sessionState == omg::SessionState::Connected) {
                ms->_metalView.session = ms->_session.get();
                ms->_metalView.needsDisplay = YES;
            }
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

            // Strictly gate MetalView input dispatch on SessionState::Connected
            if (s->_metalView) {
                s->_metalView.session = (ev.state == omg::SessionState::Connected && s->_session)
                    ? s->_session.get()
                    : nullptr;
            }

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
            if (s->_metalView) s->_metalView.session = nullptr;
            s->_sessionHeading = "Waiting for credentials...";
            s->_sessionDetail = "The remote host requested authentication parameters.";
            [s updateSessionStatsText];
            [s updateStatusOverlay];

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
    // Keep _metalView.session = nullptr until SessionState::Connected!
    _metalView.session = nullptr;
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
    // Keep _metalView.session = nullptr until SessionState::Connected!
    _metalView.session = nullptr;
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
    NSView* target = _config.profiles().empty() ? _onboardingView : _launcherView;
    target.frame = _window.contentView.bounds;
    _window.contentView = target;
    _window.title = @"OpenMobileGuac Desktop";
    if (!_config.profiles().empty()) {
        [self updateRightPane];
    }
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
        omg::secureWipeString(_activeAuth.authToken);
        _activeAuth = {};
        _activeAuthProfileId.clear();
        [self setStatus:"Your Guacamole session token expired — signing in again..." isError:YES];
        if (!_selectedProfileId.empty()) {
            [self startSignInForProfile:_selectedProfileId extraFields:{} allowHttpFallback:NO promptIfMissing:YES];
        }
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
    if (!_session || _sessionState != omg::SessionState::Connected) return;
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
    if (notification.object == _profileTable && !_suppressProfileSel) {
        const NSInteger row = _profileTable.selectedRow;
        if (row >= 0 && static_cast<size_t>(row) < _config.profiles().size()) {
            const auto& p = _config.profiles()[static_cast<size_t>(row)];
            [self selectProfileById:p.id autoLoad:YES];
        }
    }
}

@end

int main(int argc, const char* argv[])
{
    (void)argc;
    (void)argv;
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
