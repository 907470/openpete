// games/common/ios_launcher.mm - the iOS start screen shown before the game boots.
//
// Pick or add a disc image (the iOS document picker copies a .cue and its
// .bin files into Documents/Spyro Game), Play, export or import memory cards
// (Documents/Saves, with a backup of any card replaced), and share the last
// launch's logs. Touch or a game controller (D-pad/stick to move, A to choose).
// Runs inside SDL's main() on the main thread: UIKit gets a window of its own
// and the run loop is spun until Play, the same way OpenRAC's iOS app shows
// its disc setup (port/ios/bootstrap.mm there).
#import <UIKit/UIKit.h>
#import <GameController/GameController.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <string>
#include "ios_launcher.h"

static NSString* const kDiscKey = @"OpenPeteLauncherDisc";
static const unsigned long long kCardSize = 128 * 1024;

typedef NS_ENUM(NSInteger, OPSection) { OPPlay, OPDiscs, OPSaves, OPHelp, OPSectionCount };

@interface OPLauncher : UITableViewController <UIDocumentPickerDelegate>
@property(nonatomic) NSString* gamesDir;
@property(nonatomic) NSString* savesDir;
@property(nonatomic) NSString* logsDir;
@property(nonatomic) NSString* chosen;      // disc path picked to play
@property(nonatomic) BOOL done;
@property(nonatomic) NSArray<NSString*>* discs;
@property(nonatomic) NSInteger importSlot;  // 0 = adding discs, 1/2 = memory card
@property(nonatomic) NSIndexPath* focus;    // controller highlight
@end

@implementation OPLauncher

- (instancetype)init {
    return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
    NSDictionary* info = NSBundle.mainBundle.infoDictionary;
    self.title = info[@"CFBundleName"] ?: @"OpenPete";
    self.tableView.backgroundColor = [UIColor colorWithRed:0.07 green:0.05 blue:0.13 alpha:1];
    self.tableView.tableHeaderView = [self header];
    [self reload];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(controllerAppeared)
                                                 name:GCControllerDidConnectNotification object:nil];
    [self controllerAppeared];
}

- (UIView*)header {
    NSDictionary* info = NSBundle.mainBundle.infoDictionary;
    UIView* box = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 320, 96)];
    UILabel* title = [[UILabel alloc] init];
    title.text = info[@"CFBundleName"] ?: @"OpenPete";
    title.font = [UIFont systemFontOfSize:30 weight:UIFontWeightHeavy];
    title.textColor = [UIColor colorWithRed:0.80 green:0.62 blue:1.0 alpha:1];
    UILabel* sub = [[UILabel alloc] init];
    sub.text = [NSString stringWithFormat:@"Version %@  ·  plays your own disc",
                info[@"CFBundleShortVersionString"] ?: @"?"];
    sub.font = [UIFont systemFontOfSize:14];
    sub.textColor = UIColor.secondaryLabelColor;
    UIStackView* stack = [[UIStackView alloc] initWithArrangedSubviews:@[ title, sub ]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.alignment = UIStackViewAlignmentCenter;
    stack.spacing = 4;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [box addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [stack.centerXAnchor constraintEqualToAnchor:box.centerXAnchor],
        [stack.centerYAnchor constraintEqualToAnchor:box.centerYAnchor],
    ]];
    return box;
}

// ---- Files -------------------------------------------------------------

static NSArray<NSString*>* cueReferences(NSString* cuePath) {
    NSString* text = [NSString stringWithContentsOfFile:cuePath encoding:NSUTF8StringEncoding error:nil]
                  ?: [NSString stringWithContentsOfFile:cuePath encoding:NSISOLatin1StringEncoding error:nil];
    NSMutableArray* names = [NSMutableArray array];
    for (NSString* raw in [text componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]) {
        NSString* line = [raw stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if (![line.uppercaseString hasPrefix:@"FILE "]) continue;
        NSRange a = [line rangeOfString:@"\""], b = [line rangeOfString:@"\"" options:NSBackwardsSearch];
        NSString* name = (a.location != NSNotFound && b.location > a.location)
            ? [line substringWithRange:NSMakeRange(a.location + 1, b.location - a.location - 1)]
            : [line componentsSeparatedByString:@" "][1];
        [names addObject:name.lastPathComponent];
    }
    return names;
}

- (void)reload {
    NSFileManager* fm = NSFileManager.defaultManager;
    NSArray* names = [[fm contentsOfDirectoryAtPath:self.gamesDir error:nil]
                      sortedArrayUsingSelector:@selector(localizedStandardCompare:)];
    NSMutableSet* referenced = [NSMutableSet set];
    for (NSString* n in names)
        if ([n.pathExtension.lowercaseString isEqualToString:@"cue"])
            for (NSString* r in cueReferences([self.gamesDir stringByAppendingPathComponent:n]))
                [referenced addObject:r.lowercaseString];
    NSMutableArray* discs = [NSMutableArray array];
    NSSet* exts = [NSSet setWithArray:@[ @"cue", @"bin", @"iso", @"img" ]];
    for (NSString* n in names) {
        if ([n hasPrefix:@"."] || ![exts containsObject:n.pathExtension.lowercaseString]) continue;
        if ([referenced containsObject:n.lowercaseString]) continue;  // a .cue's track, shown as the .cue
        [discs addObject:[self.gamesDir stringByAppendingPathComponent:n]];
    }
    self.discs = discs;
    NSString* saved = [NSUserDefaults.standardUserDefaults stringForKey:kDiscKey];
    NSString* pick = nil;
    for (NSString* d in discs)
        if ([d.lastPathComponent isEqualToString:saved]) pick = d;
    self.chosen = pick ?: discs.firstObject;
    [self.tableView reloadData];
    [self paintFocus];
}

- (NSArray<NSString*>*)missingTracks:(NSString*)disc {
    if (![disc.pathExtension.lowercaseString isEqualToString:@"cue"]) return @[];
    NSMutableArray* missing = [NSMutableArray array];
    for (NSString* r in cueReferences(disc))
        if (![NSFileManager.defaultManager fileExistsAtPath:[self.gamesDir stringByAppendingPathComponent:r]])
            [missing addObject:r];
    return missing;
}

static NSString* sizeText(unsigned long long bytes) {
    return [NSByteCountFormatter stringFromByteCount:(long long)bytes
                                          countStyle:NSByteCountFormatterCountStyleFile];
}

- (NSString*)cardPath:(NSInteger)slot {
    return [self.savesDir stringByAppendingPathComponent:[NSString stringWithFormat:@"card%ld.mcr", (long)slot]];
}

// ---- Table -------------------------------------------------------------

- (NSInteger)numberOfSectionsInTableView:(UITableView*)tv { return OPSectionCount; }

- (NSInteger)tableView:(UITableView*)tv numberOfRowsInSection:(NSInteger)s {
    switch (s) {
        case OPPlay: return 1;
        case OPDiscs: return (NSInteger)self.discs.count + 1;
        case OPSaves: return 4;   // card 1, card 2, export, import
        default: return 1;        // logs
    }
}

- (NSString*)tableView:(UITableView*)tv titleForHeaderInSection:(NSInteger)s {
    switch (s) {
        case OPDiscs: return @"Disc image";
        case OPSaves: return @"Memory cards";
        case OPHelp: return @"Troubleshooting";
        default: return nil;
    }
}

- (NSString*)tableView:(UITableView*)tv titleForFooterInSection:(NSInteger)s {
    NSString* app = NSBundle.mainBundle.infoDictionary[@"CFBundleName"] ?: @"OpenPete";
    switch (s) {
        case OPDiscs: return [NSString stringWithFormat:
            @"Choose your .cue together with its .bin file(s), or a single .bin. Nothing is downloaded. "
             "They're kept in Files → On My iPhone → %@ → Spyro Game.", app];
        case OPSaves: return @"Importing a card first backs up the one it replaces into Saves → Backups.";
        default: return nil;
    }
}

- (UITableViewCell*)tableView:(UITableView*)tv cellForRowAtIndexPath:(NSIndexPath*)ip {
    UITableViewCell* c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
    c.backgroundColor = [UIColor colorWithRed:0.14 green:0.11 blue:0.24 alpha:1];
    c.textLabel.textColor = UIColor.labelColor;
    c.detailTextLabel.textColor = UIColor.secondaryLabelColor;
    UIColor* accent = [UIColor colorWithRed:0.80 green:0.62 blue:1.0 alpha:1];
    switch (ip.section) {
        case OPPlay: {
            BOOL ok = self.chosen && [self missingTracks:self.chosen].count == 0;
            c.textLabel.text = ok ? @"▶  Play" : @"Add your disc image to play";
            c.textLabel.font = [UIFont systemFontOfSize:22 weight:UIFontWeightBold];
            c.textLabel.textAlignment = NSTextAlignmentCenter;
            c.textLabel.textColor = ok ? UIColor.whiteColor : UIColor.secondaryLabelColor;
            c.backgroundColor = ok ? [UIColor colorWithRed:0.45 green:0.22 blue:0.80 alpha:1] : c.backgroundColor;
            break;
        }
        case OPDiscs:
            if (ip.row < (NSInteger)self.discs.count) {
                NSString* d = self.discs[ip.row];
                c.textLabel.text = d.lastPathComponent;
                NSArray* missing = [self missingTracks:d];
                NSDictionary* a = [NSFileManager.defaultManager attributesOfItemAtPath:d error:nil];
                c.detailTextLabel.text = missing.count
                    ? [NSString stringWithFormat:@"Missing %@ — add it too", [missing componentsJoinedByString:@", "]]
                    : ([d.pathExtension.lowercaseString isEqualToString:@"cue"] ? @"Cue sheet" : sizeText(a.fileSize));
                if (missing.count) c.detailTextLabel.textColor = UIColor.systemOrangeColor;
                c.accessoryType = [d isEqualToString:self.chosen] ? UITableViewCellAccessoryCheckmark
                                                                  : UITableViewCellAccessoryNone;
                c.tintColor = accent;
            } else {
                c.textLabel.text = @"Add disc image…";
                c.textLabel.textColor = accent;
                c.imageView.image = [UIImage systemImageNamed:@"plus.circle.fill"];
                c.imageView.tintColor = accent;
            }
            break;
        case OPSaves:
            if (ip.row < 2) {
                NSString* p = [self cardPath:ip.row + 1];
                NSDictionary* a = [NSFileManager.defaultManager attributesOfItemAtPath:p error:nil];
                c.textLabel.text = [NSString stringWithFormat:@"Memory card %ld", (long)ip.row + 1];
                c.detailTextLabel.text = a
                    ? [@"Last saved " stringByAppendingString:[NSDateFormatter localizedStringFromDate:a.fileModificationDate
                          dateStyle:NSDateFormatterMediumStyle timeStyle:NSDateFormatterShortStyle]]
                    : @"Empty — created when the game first saves";
                c.selectionStyle = UITableViewCellSelectionStyleNone;
                c.imageView.image = [UIImage systemImageNamed:@"memorychip"];
                c.imageView.tintColor = UIColor.secondaryLabelColor;
            } else {
                c.textLabel.text = ip.row == 2 ? @"Export memory cards…" : @"Import a memory card…";
                c.textLabel.textColor = accent;
                c.imageView.image = [UIImage systemImageNamed:ip.row == 2 ? @"square.and.arrow.up" : @"square.and.arrow.down"];
                c.imageView.tintColor = accent;
            }
            break;
        default:
            c.textLabel.text = @"Share the last launch's log…";
            c.detailTextLabel.text = @"From the last time you played — send it when something goes wrong";
            c.textLabel.textColor = accent;
            c.imageView.image = [UIImage systemImageNamed:@"doc.text.magnifyingglass"];
            c.imageView.tintColor = accent;
            break;
    }
    return c;
}

- (void)tableView:(UITableView*)tv didSelectRowAtIndexPath:(NSIndexPath*)ip {
    [tv deselectRowAtIndexPath:ip animated:YES];
    switch (ip.section) {
        case OPPlay: [self play]; break;
        case OPDiscs:
            if (ip.row < (NSInteger)self.discs.count) {
                self.chosen = self.discs[ip.row];
                [NSUserDefaults.standardUserDefaults setObject:self.chosen.lastPathComponent forKey:kDiscKey];
                [tv reloadData];
                [self paintFocus];
            } else {
                [self pickFiles:0];
            }
            break;
        case OPSaves:
            if (ip.row == 2) [self exportCards:ip];
            else if (ip.row == 3) [self chooseSlot:ip];
            break;
        default: [self shareLogs:ip]; break;
    }
}

// ---- Actions -----------------------------------------------------------

- (void)play {
    if (!self.chosen) { [self pickFiles:0]; return; }
    NSArray* missing = [self missingTracks:self.chosen];
    if (missing.count) {
        [self alert:@"A track file is missing"
            message:[NSString stringWithFormat:@"%@ needs %@. Add it with \"Add disc image…\".",
                     self.chosen.lastPathComponent, [missing componentsJoinedByString:@", "]]];
        return;
    }
    [NSUserDefaults.standardUserDefaults setObject:self.chosen.lastPathComponent forKey:kDiscKey];
    self.done = YES;
}

- (void)pickFiles:(NSInteger)slot {
    self.importSlot = slot;
    UIDocumentPickerViewController* p =
        [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[ UTTypeItem ] asCopy:YES];
    p.allowsMultipleSelection = (slot == 0);
    p.delegate = self;
    [self presentViewController:p animated:YES completion:nil];
}

- (void)documentPicker:(UIDocumentPickerViewController*)picker didPickDocumentsAtURLs:(NSArray<NSURL*>*)urls {
    NSFileManager* fm = NSFileManager.defaultManager;
    if (self.importSlot == 0) {
        NSString* firstCue = nil;
        for (NSURL* u in urls) {
            NSString* dst = [self.gamesDir stringByAppendingPathComponent:u.lastPathComponent];
            [fm removeItemAtPath:dst error:nil];
            NSError* e = nil;
            if (![fm moveItemAtURL:u toURL:[NSURL fileURLWithPath:dst] error:&e])
                [fm copyItemAtURL:u toURL:[NSURL fileURLWithPath:dst] error:&e];
            if (e) { [self alert:@"Couldn't add that file" message:e.localizedDescription]; continue; }
            NSString* ext = dst.pathExtension.lowercaseString;
            if ([ext isEqualToString:@"cue"] && !firstCue) firstCue = dst;
            else if (!firstCue && [@[ @"bin", @"iso", @"img" ] containsObject:ext]) self.chosen = dst;
        }
        if (firstCue) self.chosen = firstCue;
        if (self.chosen) [NSUserDefaults.standardUserDefaults setObject:self.chosen.lastPathComponent forKey:kDiscKey];
        [self reload];
        NSArray* missing = self.chosen ? [self missingTracks:self.chosen] : @[];
        if (missing.count)
            [self alert:@"Add the track file too"
                message:[NSString stringWithFormat:@"The cue sheet points at %@. Tap \"Add disc image…\" again and "
                         "choose it (you can select the .cue and .bin together).",
                         [missing componentsJoinedByString:@", "]]];
        return;
    }
    NSURL* u = urls.firstObject;
    NSDictionary* a = [fm attributesOfItemAtPath:u.path error:nil];
    if (a.fileSize != kCardSize) {
        [self alert:@"That isn't a memory card"
            message:@"Choose a raw PlayStation memory card file (.mcr, exactly 128 KB) — the same kind Export makes."];
        [fm removeItemAtURL:u error:nil];
        return;
    }
    NSString* dst = [self cardPath:self.importSlot];
    if ([fm fileExistsAtPath:dst]) {
        NSString* backups = [self.savesDir stringByAppendingPathComponent:@"Backups"];
        [fm createDirectoryAtPath:backups withIntermediateDirectories:YES attributes:nil error:nil];
        NSDateFormatter* f = [[NSDateFormatter alloc] init];
        f.dateFormat = @"yyyyMMdd-HHmmss";
        NSString* keep = [backups stringByAppendingPathComponent:
            [NSString stringWithFormat:@"%@-card%ld.mcr", [f stringFromDate:NSDate.date], (long)self.importSlot]];
        [fm moveItemAtPath:dst toPath:keep error:nil];
    }
    NSError* e = nil;
    if (![fm moveItemAtURL:u toURL:[NSURL fileURLWithPath:dst] error:&e])
        [fm copyItemAtURL:u toURL:[NSURL fileURLWithPath:dst] error:&e];
    if (e) [self alert:@"Couldn't import the card" message:e.localizedDescription];
    [self reload];
}

- (void)chooseSlot:(NSIndexPath*)ip {
    UIAlertController* s = [UIAlertController alertControllerWithTitle:@"Import into which card?"
        message:@"The card there now is backed up first." preferredStyle:UIAlertControllerStyleActionSheet];
    for (NSInteger slot = 1; slot <= 2; slot++)
        [s addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"Memory card %ld", (long)slot]
                                              style:UIAlertActionStyleDefault
                                            handler:^(UIAlertAction*) { [self pickFiles:slot]; }]];
    [s addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [self present:s from:ip];
}

- (void)exportCards:(NSIndexPath*)ip {
    NSMutableArray* items = [NSMutableArray array];
    for (NSInteger slot = 1; slot <= 2; slot++)
        if ([NSFileManager.defaultManager fileExistsAtPath:[self cardPath:slot]])
            [items addObject:[NSURL fileURLWithPath:[self cardPath:slot]]];
    if (!items.count) { [self alert:@"No saves yet" message:@"The game creates its memory cards the first time it saves."]; return; }
    [self present:[[UIActivityViewController alloc] initWithActivityItems:items applicationActivities:nil] from:ip];
}

- (void)shareLogs:(NSIndexPath*)ip {
    NSArray* names = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:self.logsDir error:nil]
                      sortedArrayUsingSelector:@selector(compare:)];
    // This launch's own pair of logs is the newest; the one to share is the run before it.
    NSMutableArray* stamps = [NSMutableArray array];
    for (NSString* n in names)
        if ([n hasSuffix:@".log"] && n.length >= 15 && ![stamps containsObject:[n substringToIndex:15]])
            [stamps addObject:[n substringToIndex:15]];
    if (stamps.count < 2) { [self alert:@"No earlier launch yet" message:@"Play once, then come back here to share its log."]; return; }
    NSString* stamp = stamps[stamps.count - 2];
    NSMutableArray* items = [NSMutableArray array];
    for (NSString* n in names)
        if ([n hasPrefix:stamp]) [items addObject:[NSURL fileURLWithPath:[self.logsDir stringByAppendingPathComponent:n]]];
    [self present:[[UIActivityViewController alloc] initWithActivityItems:items applicationActivities:nil] from:ip];
}

- (void)present:(UIViewController*)vc from:(NSIndexPath*)ip {
    UITableViewCell* cell = [self.tableView cellForRowAtIndexPath:ip];
    vc.popoverPresentationController.sourceView = cell ?: self.view;
    vc.popoverPresentationController.sourceRect = cell ? cell.bounds : self.view.bounds;
    [self presentViewController:vc animated:YES completion:nil];
}

- (void)alert:(NSString*)title message:(NSString*)message {
    UIAlertController* a = [UIAlertController alertControllerWithTitle:title message:message
                                                        preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    UIViewController* top = self.presentedViewController ?: self;
    [top presentViewController:a animated:YES completion:nil];
}

// ---- Game controller ---------------------------------------------------

- (void)controllerAppeared {
    for (GCController* pad in GCController.controllers) {
        GCExtendedGamepad* g = pad.extendedGamepad;
        if (!g) continue;
        __weak OPLauncher* me = self;
        g.dpad.up.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me moveFocus:-1]; };
        g.dpad.down.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me moveFocus:1]; };
        g.leftThumbstick.up.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me moveFocus:-1]; };
        g.leftThumbstick.down.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me moveFocus:1]; };
        g.buttonA.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me activate]; };
        g.buttonB.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) {
            if (p && me.presentedViewController) [me dismissViewControllerAnimated:YES completion:nil];
        };
    }
}

- (void)releaseControllers {
    for (GCController* pad in GCController.controllers) {
        GCExtendedGamepad* g = pad.extendedGamepad;
        if (!g) continue;
        g.dpad.up.pressedChangedHandler = nil;
        g.dpad.down.pressedChangedHandler = nil;
        g.leftThumbstick.up.pressedChangedHandler = nil;
        g.leftThumbstick.down.pressedChangedHandler = nil;
        g.buttonA.pressedChangedHandler = nil;
        g.buttonB.pressedChangedHandler = nil;
    }
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (BOOL)selectable:(NSIndexPath*)ip {
    return !(ip.section == OPSaves && ip.row < 2);
}

- (void)moveFocus:(NSInteger)step {
    if (self.presentedViewController) return;
    NSMutableArray* rows = [NSMutableArray array];
    for (NSInteger s = 0; s < OPSectionCount; s++)
        for (NSInteger r = 0; r < [self tableView:self.tableView numberOfRowsInSection:s]; r++) {
            NSIndexPath* ip = [NSIndexPath indexPathForRow:r inSection:s];
            if ([self selectable:ip]) [rows addObject:ip];
        }
    NSInteger at = self.focus ? (NSInteger)[rows indexOfObject:self.focus] : -1;
    if (at == NSNotFound) at = -1;
    at = MAX(0, MIN((NSInteger)rows.count - 1, at + step));
    self.focus = rows[at];
    [self paintFocus];
    [self.tableView scrollToRowAtIndexPath:self.focus atScrollPosition:UITableViewScrollPositionNone animated:YES];
}

- (void)paintFocus {
    for (UITableViewCell* c in self.tableView.visibleCells) {
        NSIndexPath* ip = [self.tableView indexPathForCell:c];
        BOOL on = self.focus && [ip isEqual:self.focus];
        c.layer.borderWidth = on ? 3 : 0;
        c.layer.borderColor = [UIColor colorWithRed:0.80 green:0.62 blue:1.0 alpha:1].CGColor;
        c.layer.cornerRadius = on ? 10 : 0;
    }
}

- (void)tableView:(UITableView*)tv willDisplayCell:(UITableViewCell*)c forRowAtIndexPath:(NSIndexPath*)ip {
    BOOL on = self.focus && [ip isEqual:self.focus];
    c.layer.borderWidth = on ? 3 : 0;
    c.layer.borderColor = [UIColor colorWithRed:0.80 green:0.62 blue:1.0 alpha:1].CGColor;
    c.layer.cornerRadius = on ? 10 : 0;
}

- (void)activate {
    if (self.presentedViewController) return;
    if (!self.focus) { [self play]; return; }
    [self tableView:self.tableView didSelectRowAtIndexPath:self.focus];
}

- (BOOL)prefersStatusBarHidden { return YES; }
@end

std::string openpete_ios_launcher_run(const std::string& games, const std::string& saves,
                                      const std::string& logs) {
    @autoreleasepool {
        OPLauncher* launcher = [[OPLauncher alloc] init];
        launcher.gamesDir = [NSString stringWithUTF8String:games.c_str()];
        launcher.savesDir = [NSString stringWithUTF8String:saves.c_str()];
        launcher.logsDir = [NSString stringWithUTF8String:logs.c_str()];
        UIWindowScene* scene = nil;
        for (UIScene* candidate in UIApplication.sharedApplication.connectedScenes)
            if ([candidate isKindOfClass:UIWindowScene.class]) { scene = (UIWindowScene*)candidate; break; }
        UIWindow* window = scene ? [[UIWindow alloc] initWithWindowScene:scene]
                                 : [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
        UINavigationController* nav = [[UINavigationController alloc] initWithRootViewController:launcher];
        nav.navigationBarHidden = YES;
        nav.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
        window.rootViewController = nav;
        [window makeKeyAndVisible];
        while (!launcher.done) {
            @autoreleasepool {
                [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
            }
        }
        [launcher releaseControllers];
        std::string disc = launcher.chosen.UTF8String;
        window.hidden = YES;
        window.rootViewController = nil;
        return disc;
    }
}
