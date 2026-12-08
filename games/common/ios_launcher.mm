// games/common/ios_launcher.mm - the iOS start screen shown before the game boots.
//
// Laid out like OpenRAC's launcher: a top bar (wordmark, version, Games /
// Saves / Logs tabs), a rail of the three games' discs, and a card for the
// selected game with its year, title, one main button, a "..." menu and
// set-up steps. A per-game app plays one game and shows the other two as not
// in this app, the way OpenRAC's iOS build shows games it has no engine for;
// the all-games app (bundle id ending ".all", OPENPETE_IOS_ALL_GAMES) plays
// all three. Each game's card lists the disc images whose serial is that
// game's (or unreadable), and remembers its own choice.
//  - Games: add a disc image with the iOS document picker (a .cue and its
//    .bin files together), choose among those added, Play.
//  - Saves: memory cards in Documents/Saves, export through the share sheet,
//    import a 128 KB .mcr into card 1 or 2 (the card replaced goes to Saves/Backups).
//  - Logs: share the previous launch's logs.
// Touch or a game controller: up/down picks a game, A presses the main
// button, X opens "...", L1/R1 change tab, B closes a sheet.
// Runs inside SDL's main() on the main thread: UIKit gets a window of its
// own and the run loop is spun until Play, as OpenRAC's iOS app does for its
// disc setup (port/ios/bootstrap.mm there).
#import <UIKit/UIKit.h>
#import <GameController/GameController.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <QuartzCore/QuartzCore.h>

#include <string>
#include "ios_launcher.h"
#include "openpete_identify.h"
#include "openpete_psx.h"

static NSString* const kDiscKey = @"OpenPeteLauncherDisc";
static NSString* const kLastKey = @"OpenPeteLauncherLastGame";
static const unsigned long long kCardSize = 128 * 1024;
// A phone: the layout tightens to fit a landscape iPhone.
static BOOL compact() {
    CGSize s = UIScreen.mainScreen.bounds.size;
    return MIN(s.width, s.height) < 500;
}

static UIColor* rgb(int hex) {
    return [UIColor colorWithRed:((hex >> 16) & 0xff) / 255.0 green:((hex >> 8) & 0xff) / 255.0
                            blue:(hex & 0xff) / 255.0 alpha:1];
}

// ---- The three games -------------------------------------------------------

@interface OPGame : NSObject
@property(nonatomic) NSString* tag;      // matches the bundle id's last component
@property(nonatomic) NSString* title;
@property(nonatomic) NSString* year;
@property(nonatomic) NSString* appName;
@property(nonatomic) UIColor* accent;    // button and year colour (desktop card frame)
@property(nonatomic) UIColor* ink;       // text on the accent
@property(nonatomic) UIColor* top;       // card gradient
@property(nonatomic) UIColor* bottom;
@end
@implementation OPGame
+ (instancetype)tag:(NSString*)tag title:(NSString*)title year:(NSString*)year app:(NSString*)app
             accent:(int)accent ink:(int)ink top:(int)top bottom:(int)bottom {
    OPGame* g = [OPGame new];
    g.tag = tag; g.title = title; g.year = year; g.appName = app;
    g.accent = rgb(accent); g.ink = rgb(ink); g.top = rgb(top); g.bottom = rgb(bottom);
    return g;
}
@end

static NSArray<OPGame*>* allGames() {
    return @[
        [OPGame tag:@"spyro1" title:@"Spyro the Dragon" year:@"1998" app:@"OpenPete Spyro 1"
             accent:0xD9B04A ink:0x1A1405 top:0x1B2550 bottom:0x090C1C],
        [OPGame tag:@"spyro2" title:@"Spyro 2: Ripto's Rage!" year:@"1999" app:@"OpenPete Spyro 2"
             accent:0xE8DDBE ink:0x2A1A2C top:0x4A2552 bottom:0x170C1A],
        [OPGame tag:@"spyro3" title:@"Spyro: Year of the Dragon" year:@"2000" app:@"OpenPete Spyro 3"
             accent:0xF2D400 ink:0x1E1500 top:0x2E1866 bottom:0x0F0820],
    ];
}

// ---- Small views -----------------------------------------------------------

@interface OPGradient : UIView
@end
@implementation OPGradient
+ (Class)layerClass { return CAGradientLayer.class; }
- (void)setTop:(UIColor*)top bottom:(UIColor*)bottom {
    CAGradientLayer* g = (CAGradientLayer*)self.layer;
    g.colors = @[ (id)top.CGColor, (id)bottom.CGColor ];
    g.startPoint = CGPointMake(0.2, 0);
    g.endPoint = CGPointMake(0.8, 1);
}
@end

// A disc drawn the way OpenPete's desktop picker draws an empty game slot.
@interface OPDisc : UIControl
@property(nonatomic) UIColor* color;
@property(nonatomic) BOOL chosen;
@property(nonatomic) BOOL owned;   // the game this app plays
@property(nonatomic) NSString* mark; // the number printed on the label
@property(nonatomic) UIImage* art;   // the disc's label scan (bundled disc_<tag>.png), when present
@end
@implementation OPDisc
- (void)drawRect:(CGRect)r {
    CGContextRef cg = UIGraphicsGetCurrentContext();
    CGRect box = CGRectInset(self.bounds, 4, 4);
    if (self.chosen) {
        [[UIColor colorWithWhite:1 alpha:0.10] setFill];
        [[UIBezierPath bezierPathWithRoundedRect:box cornerRadius:12] fill];
    }
    if (self.art) {
        CGFloat side = MIN(box.size.width, box.size.height) - 6;
        CGRect at = CGRectMake(CGRectGetMidX(box) - side / 2, CGRectGetMidY(box) - side / 2, side, side);
        // A soft shadow under the disc, as OpenRAC's rail has.
        CGContextSaveGState(cg);
        CGContextSetShadowWithColor(cg, CGSizeMake(0, 3), 5, [UIColor colorWithWhite:0 alpha:0.5].CGColor);
        [self.art drawInRect:at blendMode:kCGBlendModeNormal alpha:self.owned ? 1.0 : 0.5];
        CGContextRestoreGState(cg);
        return;
    }
    CGFloat d = MIN(box.size.width, box.size.height) - 10;
    CGRect disc = CGRectMake(CGRectGetMidX(box) - d / 2, CGRectGetMidY(box) - d / 2, d, d);
    CGFloat dim = self.owned ? 1.0 : 0.55;
    CGContextSaveGState(cg);
    CGContextSetAlpha(cg, dim);
    // Silver disc with a conical sheen.
    [[UIBezierPath bezierPathWithOvalInRect:disc] addClip];
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGFloat comps[] = {0.86,0.88,0.92,1, 0.55,0.58,0.66,1, 0.90,0.92,0.96,1, 0.50,0.53,0.60,1, 0.86,0.88,0.92,1};
    CGFloat locs[] = {0, 0.25, 0.5, 0.75, 1};
    CGGradientRef gr = CGGradientCreateWithColorComponents(cs, comps, locs, 5);
    CGContextDrawLinearGradient(cg, gr, CGPointMake(disc.origin.x, disc.origin.y),
                                CGPointMake(CGRectGetMaxX(disc), CGRectGetMaxY(disc)), 0);
    CGGradientRelease(gr); CGColorSpaceRelease(cs);
    // The printed label: the game's colour, with its number.
    CGRect label = CGRectInset(disc, d * 0.10, d * 0.10);
    [[self.color colorWithAlphaComponent:1] setFill];
    [[UIBezierPath bezierPathWithOvalInRect:label] fill];
    [[UIColor colorWithWhite:0 alpha:0.22] setFill];
    [[UIBezierPath bezierPathWithOvalInRect:CGRectInset(label, d * 0.05, d * 0.05)] fill];
    if (self.mark.length) {
        NSDictionary* at = @{ NSFontAttributeName : [UIFont systemFontOfSize:d * 0.30 weight:UIFontWeightHeavy],
                              NSForegroundColorAttributeName : [self.color colorWithAlphaComponent:1] };
        CGSize ts = [self.mark sizeWithAttributes:at];
        [self.mark drawAtPoint:CGPointMake(CGRectGetMidX(disc) - ts.width / 2, CGRectGetMidY(disc) - ts.height / 2 - d * 0.06)
                withAttributes:at];
    }
    CGContextRestoreGState(cg);
    CGContextSaveGState(cg);
    CGContextSetAlpha(cg, dim);
    // Rim and spindle hole (clear, showing the rail behind).
    [[UIColor colorWithWhite:1 alpha:0.35] setStroke];
    UIBezierPath* rim = [UIBezierPath bezierPathWithOvalInRect:CGRectInset(disc, 0.75, 0.75)];
    rim.lineWidth = 1.5; [rim stroke];
    CGRect hole = CGRectInset(disc, d * 0.43, d * 0.43);
    CGContextSetBlendMode(cg, kCGBlendModeClear);
    [[UIBezierPath bezierPathWithOvalInRect:hole] fill];
    CGContextRestoreGState(cg);
}
@end

static UIButton* makeButton(NSString* title, NSString* symbol, BOOL filled) {
    UIButtonConfiguration* c = filled ? [UIButtonConfiguration filledButtonConfiguration]
                                      : [UIButtonConfiguration grayButtonConfiguration];
    BOOL small = compact();
    c.title = title;
    if (symbol) c.image = [UIImage systemImageNamed:symbol];
    c.preferredSymbolConfigurationForImage =
        [UIImageSymbolConfiguration configurationWithPointSize:small ? 13 : 16 weight:UIImageSymbolWeightBold];
    c.imagePadding = small ? 6 : 10;
    c.cornerStyle = UIButtonConfigurationCornerStyleLarge;
    c.contentInsets = small ? NSDirectionalEdgeInsetsMake(9, 14, 9, 14) : NSDirectionalEdgeInsetsMake(12, 20, 12, 20);
    c.titleLineBreakMode = NSLineBreakByClipping;
    CGFloat size = filled ? (small ? 16 : 19) : (small ? 14 : 16);
    c.titleTextAttributesTransformer = ^NSDictionary*(NSDictionary* attrs) {
        NSMutableDictionary* out = [attrs mutableCopy];
        out[NSFontAttributeName] = [UIFont systemFontOfSize:size weight:UIFontWeightBold];
        return out;
    };
    UIButton* b = [UIButton buttonWithConfiguration:c primaryAction:nil];
    // A label never wraps to two lines: the bar gives way elsewhere.
    [b setContentCompressionResistancePriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    [b setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    b.titleLabel.numberOfLines = 1;
    return b;
}

static UILabel* makeLabel(CGFloat size, UIFontWeight weight, UIColor* color) {
    UILabel* l = [UILabel new];
    l.font = [UIFont systemFontOfSize:size weight:weight];
    l.textColor = color;
    l.numberOfLines = 0;
    return l;
}

// ---- The start screen ------------------------------------------------------

typedef NS_ENUM(NSInteger, OPTab) { OPTabGames, OPTabSaves, OPTabLogs };

@interface OPLauncher : UIViewController <UIDocumentPickerDelegate>
@property(nonatomic) NSString* gamesDir;
@property(nonatomic) NSString* savesDir;
@property(nonatomic) NSString* logsDir;
@property(nonatomic) NSString* chosen;          // disc image to play (set by Play)
@property(nonatomic) NSMutableDictionary<NSString*, NSString*>* picked;   // game tag -> its chosen disc
@property(nonatomic) NSMutableDictionary<NSString*, NSString*>* discGame; // disc path -> game tag, "" unknown
@property(nonatomic) NSSet<NSNumber*>* owned;   // indices of the games this app plays
@property(nonatomic) BOOL allGames;
@property(nonatomic) BOOL done;
@property(nonatomic) NSArray<NSString*>* discs;
@property(nonatomic) NSArray<OPGame*>* games;
@property(nonatomic) NSInteger mine;            // index of the game this app plays
@property(nonatomic) NSInteger shown;           // index of the game on the card
@property(nonatomic) OPTab tab;
@property(nonatomic) NSInteger importSlot;      // 0 = disc images, 1/2 = memory card
// Views
@property(nonatomic) OPGradient* backdrop;
@property(nonatomic) UIImageView* artView;
@property(nonatomic) OPGradient* card;
@property(nonatomic) NSArray<UIButton*>* tabs;
@property(nonatomic) NSArray<OPDisc*>* rail;
@property(nonatomic) UILabel* yearLabel;
@property(nonatomic) UILabel* titleLabel;
@property(nonatomic) UIButton* mainButton;
@property(nonatomic) UIButton* moreButton;
@property(nonatomic) UIButton* resButton;
- (void)updateResolution;
@property(nonatomic) UILabel* note;
@property(nonatomic) UIStackView* steps;
@property(nonatomic) UIStackView* gamesPane;
@property(nonatomic) UIStackView* savesPane;
@property(nonatomic) UIStackView* logsPane;
@property(nonatomic) UILabel* versionChip;
@end

@implementation OPLauncher

- (void)viewDidLoad {
    [super viewDidLoad];
    self.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
    self.games = allGames();
    NSString* tag = [NSBundle.mainBundle.bundleIdentifier componentsSeparatedByString:@"."].lastObject;
    self.mine = 0;
    for (NSUInteger i = 0; i < self.games.count; i++)
        if ([self.games[i].tag isEqualToString:tag]) self.mine = (NSInteger)i;
    self.allGames = [tag isEqualToString:@"all"];
    NSMutableSet* owned = [NSMutableSet set];
    for (NSUInteger i = 0; i < self.games.count; i++)
        if (self.allGames || (NSInteger)i == self.mine) [owned addObject:@(i)];
    self.owned = owned;
    if (self.allGames) {
        NSString* last = [NSUserDefaults.standardUserDefaults stringForKey:kLastKey];
        for (NSUInteger i = 0; i < self.games.count; i++)
            if ([self.games[i].tag isEqualToString:last]) self.mine = (NSInteger)i;
    }
    self.picked = [NSMutableDictionary dictionary];
    self.discGame = [NSMutableDictionary dictionary];
    self.shown = self.mine;
    [self build];
    [self reload];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(controllerAppeared)
                                                 name:GCControllerDidConnectNotification object:nil];
    [self controllerAppeared];
}

- (BOOL)prefersStatusBarHidden { return YES; }
- (BOOL)prefersHomeIndicatorAutoHidden { return YES; }

- (void)build {
    UIView* v = self.view;
    v.backgroundColor = rgb(0x151024);
    self.backdrop = [OPGradient new];
    self.backdrop.alpha = 0.55;
    self.backdrop.translatesAutoresizingMaskIntoConstraints = NO;
    [v addSubview:self.backdrop];
    // The game's artwork behind the screen (Artwork/<tag>.jpg), dimmed so the card stays legible.
    self.artView = [UIImageView new];
    self.artView.contentMode = UIViewContentModeScaleAspectFill;
    self.artView.clipsToBounds = YES;
    self.artView.alpha = 0.40;
    self.artView.translatesAutoresizingMaskIntoConstraints = NO;
    [v addSubview:self.artView];
    UIView* scrim = [UIView new];
    scrim.backgroundColor = [rgb(0x151024) colorWithAlphaComponent:0.35];
    scrim.translatesAutoresizingMaskIntoConstraints = NO;
    [v addSubview:scrim];
    [NSLayoutConstraint activateConstraints:@[
        [self.artView.leadingAnchor constraintEqualToAnchor:v.leadingAnchor],
        [self.artView.trailingAnchor constraintEqualToAnchor:v.trailingAnchor],
        [self.artView.topAnchor constraintEqualToAnchor:v.topAnchor],
        [self.artView.bottomAnchor constraintEqualToAnchor:v.bottomAnchor],
        [scrim.leadingAnchor constraintEqualToAnchor:v.leadingAnchor],
        [scrim.trailingAnchor constraintEqualToAnchor:v.trailingAnchor],
        [scrim.topAnchor constraintEqualToAnchor:v.topAnchor],
        [scrim.bottomAnchor constraintEqualToAnchor:v.bottomAnchor],
    ]];

    // Top bar: wordmark, version, tabs.
    UILabel* mark = [UILabel new];
    mark.attributedText = [[NSAttributedString alloc] initWithString:@"OPENPETE" attributes:@{
        NSFontAttributeName : [UIFont monospacedSystemFontOfSize:compact() ? 20 : 26 weight:UIFontWeightBlack],
        NSForegroundColorAttributeName : rgb(0xF28A1E),
        NSKernAttributeName : compact() ? @2 : @3,
    }];
    [mark setContentCompressionResistancePriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    NSString* version = NSBundle.mainBundle.infoDictionary[@"CFBundleShortVersionString"] ?: @"?";
    self.versionChip = makeLabel(compact() ? 12 : 13, UIFontWeightBold, rgb(0xF28A1E));
    self.versionChip.numberOfLines = 1;
    self.versionChip.text = [NSString stringWithFormat:@"  %@  ", version];
    self.versionChip.backgroundColor = [UIColor colorWithWhite:1 alpha:0.07];
    self.versionChip.layer.cornerRadius = 8;
    self.versionChip.clipsToBounds = YES;
    NSMutableArray* tabs = [NSMutableArray array];
    NSArray* names = @[ @"Games", @"Saves", @"Logs" ];
    NSArray* symbols = @[ @"books.vertical.fill", @"memorychip", @"doc.text.magnifyingglass" ];
    for (NSInteger i = 0; i < 3; i++) {
        UIButton* b = makeButton(names[i], symbols[i], NO);
        b.tag = i;
        [b addTarget:self action:@selector(tabTapped:) forControlEvents:UIControlEventTouchUpInside];
        [tabs addObject:b];
    }
    self.tabs = tabs;
    UIStackView* tabRow = [[UIStackView alloc] initWithArrangedSubviews:tabs];
    tabRow.spacing = compact() ? 8 : 10;
    UIView* spacer = [UIView new];
    [spacer setContentHuggingPriority:1 forAxis:UILayoutConstraintAxisHorizontal];
    UIStackView* bar = [[UIStackView alloc] initWithArrangedSubviews:@[ mark, self.versionChip, tabRow, spacer ]];
    bar.spacing = compact() ? 10 : 16;
    bar.alignment = UIStackViewAlignmentCenter;
    [bar setCustomSpacing:compact() ? 16 : 28 afterView:self.versionChip];
    bar.translatesAutoresizingMaskIntoConstraints = NO;
    [v addSubview:bar];
    UIView* rule = [UIView new];
    rule.backgroundColor = [UIColor colorWithWhite:1 alpha:0.10];
    rule.translatesAutoresizingMaskIntoConstraints = NO;
    [v addSubview:rule];

    // Left rail: the three discs.
    NSMutableArray* rail = [NSMutableArray array];
    for (NSInteger i = 0; i < (NSInteger)self.games.count; i++) {
        OPDisc* d = [OPDisc new];
        d.backgroundColor = UIColor.clearColor;
        d.color = self.games[i].accent;
        d.owned = [self.owned containsObject:@(i)];
        d.tag = i;
        d.mark = [NSString stringWithFormat:@"%ld", (long)(i + 1)];
        NSString* art = [NSBundle.mainBundle pathForResource:[@"disc_" stringByAppendingString:self.games[i].tag] ofType:@"png"];
        d.art = art ? [UIImage imageWithContentsOfFile:art] : nil;
        d.opaque = NO;
        d.accessibilityLabel = self.games[i].title;
        [d addTarget:self action:@selector(discTapped:) forControlEvents:UIControlEventTouchUpInside];
        CGFloat side = compact() ? 64 : 76;
        [d.widthAnchor constraintEqualToConstant:side].active = YES;
        [d.heightAnchor constraintEqualToConstant:side].active = YES;
        [rail addObject:d];
    }
    self.rail = rail;
    UIStackView* railStack = [[UIStackView alloc] initWithArrangedSubviews:rail];
    railStack.axis = UILayoutConstraintAxisVertical;
    railStack.spacing = compact() ? 6 : 10;
    railStack.translatesAutoresizingMaskIntoConstraints = NO;
    [v addSubview:railStack];

    // The card.
    self.card = [OPGradient new];
    self.card.layer.cornerRadius = compact() ? 22 : 28;
    self.card.layer.borderWidth = 1;
    self.card.layer.borderColor = [UIColor colorWithWhite:1 alpha:0.08].CGColor;
    self.card.clipsToBounds = YES;
    self.card.translatesAutoresizingMaskIntoConstraints = NO;
    [v addSubview:self.card];

    self.yearLabel = makeLabel(15, UIFontWeightBold, UIColor.whiteColor);
    self.titleLabel = makeLabel(compact() ? 30 : 38, UIFontWeightHeavy, UIColor.whiteColor);
    self.titleLabel.numberOfLines = 1;
    self.titleLabel.adjustsFontSizeToFitWidth = YES;
    self.titleLabel.minimumScaleFactor = 0.6;
    self.mainButton = makeButton(@"Play", @"play.fill", YES);
    [self.mainButton addTarget:self action:@selector(mainTapped) forControlEvents:UIControlEventTouchUpInside];
    [self.mainButton.widthAnchor constraintGreaterThanOrEqualToConstant:compact() ? 240 : 280].active = YES;
    self.moreButton = makeButton(nil, @"ellipsis", NO);
    self.moreButton.showsMenuAsPrimaryAction = YES;
    self.resButton = makeButton(nil, @"slider.horizontal.3", NO);
    self.resButton.showsMenuAsPrimaryAction = YES;
    UIStackView* buttons = [[UIStackView alloc] initWithArrangedSubviews:@[ self.mainButton, self.resButton, self.moreButton ]];
    buttons.spacing = 12;
    self.note = makeLabel(compact() ? 13 : 15, UIFontWeightMedium, UIColor.whiteColor);
    self.note.numberOfLines = 2;
    self.steps = [UIStackView new];
    self.steps.spacing = compact() ? 18 : 26;
    self.gamesPane = [[UIStackView alloc] initWithArrangedSubviews:@[ self.yearLabel, self.titleLabel, buttons,
                                                                      self.note, self.steps ]];
    self.gamesPane.axis = UILayoutConstraintAxisVertical;
    self.gamesPane.alignment = UIStackViewAlignmentLeading;
    self.gamesPane.spacing = compact() ? 10 : 14;
    [self.gamesPane setCustomSpacing:compact() ? 2 : 4 afterView:self.yearLabel];
    [self.gamesPane setCustomSpacing:compact() ? 12 : 18 afterView:self.titleLabel];

    self.savesPane = [UIStackView new];
    self.savesPane.axis = UILayoutConstraintAxisVertical;
    self.savesPane.alignment = UIStackViewAlignmentLeading;
    self.savesPane.spacing = 12;
    self.logsPane = [UIStackView new];
    self.logsPane.axis = UILayoutConstraintAxisVertical;
    self.logsPane.alignment = UIStackViewAlignmentLeading;
    self.logsPane.spacing = 12;
    CGFloat inset = compact() ? 24 : 36;
    for (UIStackView* pane in @[ self.gamesPane, self.savesPane, self.logsPane ]) {
        pane.translatesAutoresizingMaskIntoConstraints = NO;
        [self.card addSubview:pane];
        [NSLayoutConstraint activateConstraints:@[
            [pane.leadingAnchor constraintEqualToAnchor:self.card.leadingAnchor constant:inset],
            [pane.trailingAnchor constraintLessThanOrEqualToAnchor:self.card.trailingAnchor constant:-inset],
            [pane.centerYAnchor constraintEqualToAnchor:self.card.centerYAnchor],
            [pane.topAnchor constraintGreaterThanOrEqualToAnchor:self.card.topAnchor constant:compact() ? 12 : 20],
        ]];
    }

    UILayoutGuide* safe = v.safeAreaLayoutGuide;
    BOOL small = compact();
    [NSLayoutConstraint activateConstraints:@[
        [self.backdrop.leadingAnchor constraintEqualToAnchor:v.leadingAnchor],
        [self.backdrop.trailingAnchor constraintEqualToAnchor:v.trailingAnchor],
        [self.backdrop.topAnchor constraintEqualToAnchor:v.topAnchor],
        [self.backdrop.bottomAnchor constraintEqualToAnchor:v.bottomAnchor],
        [bar.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:16],
        [bar.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16],
        [bar.topAnchor constraintEqualToAnchor:v.topAnchor constant:small ? 8 : 12],
        [bar.heightAnchor constraintEqualToConstant:small ? 40 : 48],
        [rule.leadingAnchor constraintEqualToAnchor:v.leadingAnchor],
        [rule.trailingAnchor constraintEqualToAnchor:v.trailingAnchor],
        [rule.topAnchor constraintEqualToAnchor:bar.bottomAnchor constant:small ? 6 : 10],
        [rule.heightAnchor constraintEqualToConstant:1],
        [railStack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:8],
        [railStack.topAnchor constraintEqualToAnchor:rule.bottomAnchor constant:small ? 10 : 16],
        [self.card.leadingAnchor constraintEqualToAnchor:railStack.trailingAnchor constant:small ? 14 : 22],
        [self.card.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16],
        [self.card.topAnchor constraintEqualToAnchor:rule.bottomAnchor constant:small ? 10 : 16],
        // Above the home indicator: on a landscape iPhone it sat over the card's bottom edge.
        [self.card.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:small ? -4 : -16],
    ]];
}

// ---- Files -----------------------------------------------------------------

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
    for (NSString* d in discs)
        if (!self.discGame[d]) self.discGame[d] = [self gameOfDisc:d];
    for (OPGame* g in self.games) {
        NSArray* mine = [self discsFor:g];
        NSString* saved = [NSUserDefaults.standardUserDefaults stringForKey:[self discKey:g]];
        NSString* pick = nil;
        for (NSString* d in mine)
            if ([d.lastPathComponent isEqualToString:saved]) pick = d;
        if (!pick && [mine containsObject:self.picked[g.tag]]) pick = self.picked[g.tag];
        if (!pick) pick = mine.firstObject;
        if (pick) self.picked[g.tag] = pick; else [self.picked removeObjectForKey:g.tag];
    }
    [self refresh];
}

// The game whose serial the disc carries ("spyro1"), or "" when it cannot be read
// (a .cue whose track is not added yet) or is no game OpenPete knows.
- (NSString*)gameOfDisc:(NSString*)disc {
    char serial[32];
    if ([self missingTracks:disc].count ||
        openpete_psx_read_disc_serial(disc.fileSystemRepresentation, serial, sizeof serial) != 0)
        return @"";
    const char* gid = openpete_game_for_serial(serial);
    return gid ? [[NSString stringWithUTF8String:gid] stringByReplacingOccurrencesOfString:@"-" withString:@""] : @"";
}

// The disc images shown on a game's card: its own, and any whose game is unknown.
- (NSArray<NSString*>*)discsFor:(OPGame*)g {
    NSMutableArray* out = [NSMutableArray array];
    for (NSString* d in self.discs) {
        NSString* t = self.discGame[d];
        if (!t.length || [t isEqualToString:g.tag]) [out addObject:d];
    }
    return out;
}

- (NSString*)discKey:(OPGame*)g {
    return self.allGames ? [kDiscKey stringByAppendingFormat:@".%@", g.tag] : kDiscKey;
}

- (BOOL)plays:(NSInteger)index { return [self.owned containsObject:@(index)]; }

- (NSArray<NSString*>*)missingTracks:(NSString*)disc {
    if (![disc.pathExtension.lowercaseString isEqualToString:@"cue"]) return @[];
    NSMutableArray* missing = [NSMutableArray array];
    for (NSString* r in cueReferences(disc))
        if (![NSFileManager.defaultManager fileExistsAtPath:[self.gamesDir stringByAppendingPathComponent:r]])
            [missing addObject:r];
    return missing;
}

- (NSString*)cardPath:(NSInteger)slot {
    return [self.savesDir stringByAppendingPathComponent:[NSString stringWithFormat:@"card%ld.mcr", (long)slot]];
}

- (void)remember:(NSString*)disc forGame:(OPGame*)g {
    self.picked[g.tag] = disc;
    [NSUserDefaults.standardUserDefaults setObject:disc.lastPathComponent forKey:[self discKey:g]];
}

// ---- Drawing the state -----------------------------------------------------

- (UIView*)step:(NSString*)text done:(BOOL)done color:(UIColor*)color {
    UIImageView* dot = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:done ? @"checkmark.circle.fill"
                                                                                          : @"circle.fill"]];
    dot.tintColor = done ? rgb(0x7CD992) : [UIColor colorWithWhite:1 alpha:0.18];
    dot.preferredSymbolConfiguration = [UIImageSymbolConfiguration configurationWithPointSize:20];
    dot.contentMode = UIViewContentModeScaleAspectFit;
    dot.translatesAutoresizingMaskIntoConstraints = NO;
    [dot.widthAnchor constraintEqualToConstant:22].active = YES;
    [dot.heightAnchor constraintEqualToConstant:22].active = YES;
    [dot setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    UILabel* l = makeLabel(17, UIFontWeightMedium, done ? rgb(0x7CD992) : color);
    l.text = text;
    UIStackView* s = [[UIStackView alloc] initWithArrangedSubviews:@[ dot, l ]];
    s.spacing = 8;
    s.alignment = UIStackViewAlignmentCenter;
    return s;
}

- (void)refresh {
    OPGame* g = self.games[self.shown];
    [self.backdrop setTop:g.top bottom:rgb(0x151024)];
    self.artView.image = [self artworkFor:g];
    [self.card setTop:g.top bottom:g.bottom];
    self.versionChip.textColor = rgb(0xF28A1E);
    for (UIButton* b in self.tabs) {
        UIButtonConfiguration* c = b.configuration;
        BOOL on = (b.tag == self.tab);
        c.baseBackgroundColor = on ? g.accent : [UIColor colorWithWhite:1 alpha:0.07];
        c.baseForegroundColor = on ? g.ink : g.accent;
        b.configuration = c;
    }
    for (OPDisc* d in self.rail) {
        d.chosen = (self.tab == OPTabGames && d.tag == self.shown);
        [d setNeedsDisplay];
    }
    self.gamesPane.hidden = self.tab != OPTabGames;
    self.savesPane.hidden = self.tab != OPTabSaves;
    self.logsPane.hidden = self.tab != OPTabLogs;
    if (self.tab == OPTabSaves) [self fillSaves:g];
    if (self.tab == OPTabLogs) [self fillLogs:g];

    // Games
    self.yearLabel.attributedText = [[NSAttributedString alloc] initWithString:g.year attributes:@{
        NSFontAttributeName : [UIFont systemFontOfSize:16 weight:UIFontWeightBold],
        NSForegroundColorAttributeName : g.accent, NSKernAttributeName : @4 }];
    self.titleLabel.text = g.title;
    BOOL mine = [self plays:self.shown];
    NSString* disc = self.picked[g.tag];
    BOOL have = disc != nil;
    NSArray* missing = have ? [self missingTracks:disc] : @[];
    BOOL ready = mine && have && missing.count == 0;
    UIButtonConfiguration* c = self.mainButton.configuration;
    if (!mine) {
        c = [UIButtonConfiguration grayButtonConfiguration];
        c.title = @"Not in this app";
        c.image = [UIImage systemImageNamed:@"play.fill"];
        c.baseForegroundColor = [UIColor colorWithWhite:1 alpha:0.45];
    } else {
        c = [UIButtonConfiguration filledButtonConfiguration];
        c.title = ready ? @"Play" : (have ? @"Add the missing track" : @"Set up from your disc");
        c.image = [UIImage systemImageNamed:ready ? @"play.fill" : @"opticaldisc"];
        c.baseBackgroundColor = g.accent;
        c.baseForegroundColor = g.ink;
    }
    BOOL small = compact();
    c.imagePadding = small ? 10 : 12;
    c.cornerStyle = UIButtonConfigurationCornerStyleLarge;
    c.contentInsets = small ? NSDirectionalEdgeInsetsMake(12, 22, 12, 22) : NSDirectionalEdgeInsetsMake(16, 28, 16, 28);
    c.titleLineBreakMode = NSLineBreakByTruncatingTail;
    c.titleTextAttributesTransformer = ^NSDictionary*(NSDictionary* attrs) {
        NSMutableDictionary* out = [attrs mutableCopy];
        out[NSFontAttributeName] = [UIFont systemFontOfSize:small ? 18 : 20 weight:UIFontWeightBold];
        return out;
    };
    self.mainButton.configuration = c;
    self.mainButton.enabled = mine;
    UIButtonConfiguration* m = self.moreButton.configuration;
    m.baseBackgroundColor = [UIColor colorWithWhite:0 alpha:0.35];
    m.baseForegroundColor = UIColor.whiteColor;
    m.contentInsets = small ? NSDirectionalEdgeInsetsMake(12, 18, 12, 18) : NSDirectionalEdgeInsetsMake(16, 22, 16, 22);
    self.moreButton.configuration = m;
    self.moreButton.hidden = !mine;
    self.moreButton.menu = [self moreMenu];
    [self updateResolution];

    if (!mine) {
        self.note.text = [NSString stringWithFormat:@"This app plays %@. %@ is its own app: %@.",
                          self.games[self.mine].title, g.title, g.appName];
        self.note.textColor = g.accent;
    } else if (missing.count) {
        self.note.text = [NSString stringWithFormat:@"%@ needs %@. Add it with “Set up from your disc”.",
                          disc.lastPathComponent, [missing componentsJoinedByString:@", "]];
        self.note.textColor = rgb(0xFFB45C);
    } else if (have) {
        self.note.text = disc.lastPathComponent;
        self.note.textColor = [UIColor colorWithWhite:1 alpha:0.6];
    } else {
        self.note.text = [NSString stringWithFormat:@"Choose your own %@ disc image: the .cue with its .bin file(s), "
                          "or one .bin. Nothing is downloaded.", g.title];
        self.note.textColor = [UIColor colorWithWhite:1 alpha:0.75];
    }
    for (UIView* s in self.steps.arrangedSubviews) [s removeFromSuperview];
    self.steps.hidden = !mine;
    [self.steps addArrangedSubview:[self step:@"Disc set up" done:have color:g.accent]];
    [self.steps addArrangedSubview:[self step:@"Tracks found" done:have && !missing.count color:g.accent]];
    [self.steps addArrangedSubview:[self step:@"Ready to play" done:ready color:g.accent]];
}

- (NSString*)artDir {
    NSString* d = [self.gamesDir.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"Artwork"];
    [NSFileManager.defaultManager createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:nil];
    return d;
}

- (UIImage*)artworkFor:(OPGame*)g {
    for (NSString* ext in @[ @"jpg", @"jpeg", @"png", @"webp" ]) {
        NSString* p = [[self artDir] stringByAppendingPathComponent:[g.tag stringByAppendingPathExtension:ext]];
        UIImage* i = [UIImage imageWithContentsOfFile:p];
        if (i) return i;
    }
    return nil;
}

// Fetch a hero image for the game from SteamGridDB with the user's own API key
// (steamgriddb.com -> Preferences -> API), and keep it in Artwork/.
- (void)fetchArtwork:(OPGame*)g {
    NSString* key = [NSUserDefaults.standardUserDefaults stringForKey:@"OpenPeteSGDBKey"];
    if (!key.length) { [self askKey:^{ [self fetchArtwork:g]; }]; return; }
    __weak OPLauncher* me = self;
    NSURLSession* ses = NSURLSession.sharedSession;
    NSURL* (^api)(NSString*) = ^NSURL*(NSString* path) {
        return [NSURL URLWithString:[@"https://www.steamgriddb.com/api/v2/" stringByAppendingString:path]];
    };
    NSMutableURLRequest* q = [NSMutableURLRequest requestWithURL:
        api([@"search/autocomplete/" stringByAppendingString:
             [g.title stringByAddingPercentEncodingWithAllowedCharacters:NSCharacterSet.URLPathAllowedCharacterSet]])];
    [q setValue:[@"Bearer " stringByAppendingString:key] forHTTPHeaderField:@"Authorization"];
    [[ses dataTaskWithRequest:q completionHandler:^(NSData* d, NSURLResponse*, NSError* e) {
        NSDictionary* j = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
        NSArray* hits = [j[@"data"] isKindOfClass:NSArray.class] ? j[@"data"] : nil;
        if (!hits.count) {
            dispatch_async(dispatch_get_main_queue(), ^{
                [me alert:@"No artwork" message:e ? e.localizedDescription
                    : @"SteamGridDB had no match (or the API key was refused)."]; });
            return;
        }
        NSMutableURLRequest* q2 = [NSMutableURLRequest requestWithURL:
            api([NSString stringWithFormat:@"heroes/game/%@", hits[0][@"id"]])];
        [q2 setValue:[@"Bearer " stringByAppendingString:key] forHTTPHeaderField:@"Authorization"];
        [[ses dataTaskWithRequest:q2 completionHandler:^(NSData* d2, NSURLResponse*, NSError*) {
            NSDictionary* j2 = d2 ? [NSJSONSerialization JSONObjectWithData:d2 options:0 error:nil] : nil;
            NSArray* heroes = [j2[@"data"] isKindOfClass:NSArray.class] ? j2[@"data"] : nil;
            NSURL* u = heroes.count ? [NSURL URLWithString:heroes[0][@"url"]] : nil;
            if (!u) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    [me alert:@"No artwork" message:@"SteamGridDB has no background for this game."]; });
                return;
            }
            [[ses dataTaskWithURL:u completionHandler:^(NSData* img, NSURLResponse*, NSError*) {
                UIImage* ui = img ? [UIImage imageWithData:img] : nil;
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (!ui) { [me alert:@"No artwork" message:@"The image did not download."]; return; }
                    NSString* dst = [[me artDir] stringByAppendingPathComponent:[g.tag stringByAppendingString:@".jpg"]];
                    [UIImageJPEGRepresentation(ui, 0.9) writeToFile:dst atomically:YES];
                    [me refresh];
                });
            }] resume];
        }] resume];
    }] resume];
}

- (void)askKey:(void (^)(void))then {
    UIAlertController* a = [UIAlertController alertControllerWithTitle:@"SteamGridDB API key"
        message:@"Free at steamgriddb.com → Preferences → API. It stays on this device."
        preferredStyle:UIAlertControllerStyleAlert];
    [a addTextFieldWithConfigurationHandler:^(UITextField* t) {
        t.placeholder = @"API key"; t.autocorrectionType = UITextAutocorrectionTypeNo;
        t.autocapitalizationType = UITextAutocapitalizationTypeNone;
        t.text = [NSUserDefaults.standardUserDefaults stringForKey:@"OpenPeteSGDBKey"];
    }];
    [a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [a addAction:[UIAlertAction actionWithTitle:@"Save" style:UIAlertActionStyleDefault handler:^(UIAlertAction*) {
        NSString* k = [a.textFields.firstObject.text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        [NSUserDefaults.standardUserDefaults setObject:k forKey:@"OpenPeteSGDBKey"];
        if (k.length && then) then();
    }]];
    [self presentViewController:a animated:YES completion:nil];
}

- (UIMenu*)moreMenu {
    __weak OPLauncher* me = self;
    NSMutableArray* items = [NSMutableArray array];
    [items addObject:[UIAction actionWithTitle:@"Add a disc image…" image:[UIImage systemImageNamed:@"plus.circle"]
                                    identifier:nil handler:^(UIAction*) { [me pickFiles:0]; }]];
    OPGame* g = self.games[self.shown];
    NSArray* mine = [self discsFor:g];
    if (mine.count > 1) {
        NSMutableArray* choices = [NSMutableArray array];
        for (NSString* d in mine) {
            UIAction* a = [UIAction actionWithTitle:d.lastPathComponent image:nil identifier:nil
                                            handler:^(UIAction*) { [me remember:d forGame:g]; [me refresh]; }];
            a.state = [d isEqualToString:self.picked[g.tag]] ? UIMenuElementStateOn : UIMenuElementStateOff;
            [choices addObject:a];
        }
        [items addObject:[UIMenu menuWithTitle:@"Play a different disc" image:[UIImage systemImageNamed:@"opticaldisc"]
                                    identifier:nil options:(UIMenuOptions)0 children:choices]];
    }
    OPGame* art = self.games[self.shown];
    [items addObject:[UIAction actionWithTitle:@"Get background from SteamGridDB" image:[UIImage systemImageNamed:@"photo"]
                                    identifier:nil handler:^(UIAction*) { [me fetchArtwork:art]; }]];
    [items addObject:[UIAction actionWithTitle:@"SteamGridDB API key…" image:[UIImage systemImageNamed:@"key"]
                                    identifier:nil handler:^(UIAction*) { [me askKey:nil]; }]];
    [items addObject:[UIAction actionWithTitle:@"Where are my files?" image:[UIImage systemImageNamed:@"folder"]
                                    identifier:nil handler:^(UIAction*) {
        NSString* app = NSBundle.mainBundle.infoDictionary[@"CFBundleName"] ?: @"OpenPete";
        [me alert:@"Your files"
          message:[NSString stringWithFormat:@"Open the Files app → On My iPhone → %@.\n\n"
                   "Artwork: backgrounds (spyro1.jpg …), or drop your own\nSpyro Game: your disc images\nSaves: memory cards\nLogs: one pair per launch", app]];
    }]];
    return [UIMenu menuWithChildren:items];
}

- (UIButton*)paneButton:(NSString*)title symbol:(NSString*)symbol action:(SEL)action game:(OPGame*)g {
    UIButton* b = makeButton(title, symbol, YES);
    UIButtonConfiguration* c = b.configuration;
    c.baseBackgroundColor = g.accent;
    c.baseForegroundColor = g.ink;
    b.configuration = c;
    [b addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    return b;
}

- (void)fillSaves:(OPGame*)g {
    for (UIView* s in self.savesPane.arrangedSubviews) [s removeFromSuperview];
    UILabel* head = makeLabel(compact() ? 24 : 30, UIFontWeightHeavy, UIColor.whiteColor);
    head.text = @"Memory cards";
    [self.savesPane addArrangedSubview:head];
    for (NSInteger slot = 1; slot <= 2; slot++) {
        NSDictionary* a = [NSFileManager.defaultManager attributesOfItemAtPath:[self cardPath:slot] error:nil];
        UILabel* l = makeLabel(17, UIFontWeightMedium, [UIColor colorWithWhite:1 alpha:0.85]);
        l.text = [NSString stringWithFormat:@"Card %ld — %@", (long)slot, a
            ? [@"last saved " stringByAppendingString:[NSDateFormatter localizedStringFromDate:a.fileModificationDate
                  dateStyle:NSDateFormatterMediumStyle timeStyle:NSDateFormatterShortStyle]]
            : @"empty (made the first time the game saves)"];
        [self.savesPane addArrangedSubview:l];
    }
    UIStackView* row = [[UIStackView alloc] initWithArrangedSubviews:@[
        [self paneButton:@"Export" symbol:@"square.and.arrow.up" action:@selector(exportCards:) game:g],
        [self paneButton:@"Import a card" symbol:@"square.and.arrow.down" action:@selector(chooseSlot:) game:g],
    ]];
    row.spacing = 12;
    [self.savesPane addArrangedSubview:row];
    [self.savesPane setCustomSpacing:18 afterView:self.savesPane.arrangedSubviews[2]];
    UILabel* foot = makeLabel(14, UIFontWeightRegular, [UIColor colorWithWhite:1 alpha:0.55]);
    foot.text = @"Importing replaces that card; the old one is kept in Saves → Backups.";
    [self.savesPane addArrangedSubview:foot];
}

- (void)fillLogs:(OPGame*)g {
    for (UIView* s in self.logsPane.arrangedSubviews) [s removeFromSuperview];
    UILabel* head = makeLabel(compact() ? 24 : 30, UIFontWeightHeavy, UIColor.whiteColor);
    head.text = @"Logs";
    UILabel* body = makeLabel(17, UIFontWeightMedium, [UIColor colorWithWhite:1 alpha:0.85]);
    body.text = @"If the game crashed or misbehaved, share the log from the last time you played.";
    [self.logsPane addArrangedSubview:head];
    [self.logsPane addArrangedSubview:body];
    [self.logsPane addArrangedSubview:[self paneButton:@"Share the last log" symbol:@"square.and.arrow.up"
                                                action:@selector(shareLogs:) game:g]];
}

// ---- Actions ---------------------------------------------------------------

- (void)tabTapped:(UIButton*)b { self.tab = (OPTab)b.tag; [self refresh]; }

- (void)discTapped:(OPDisc*)d {
    self.shown = d.tag;
    self.tab = OPTabGames;
    [self refresh];
}

- (void)mainTapped {
    if (![self plays:self.shown]) return;
    OPGame* g = self.games[self.shown];
    NSString* disc = self.picked[g.tag];
    if (!disc || [self missingTracks:disc].count) { [self pickFiles:0]; return; }
    [self remember:disc forGame:g];
    [NSUserDefaults.standardUserDefaults setObject:g.tag forKey:kLastKey];
    self.chosen = disc;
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
        NSString* cue = nil;
        NSString* image = nil;
        for (NSURL* u in urls) {
            NSString* dst = [self.gamesDir stringByAppendingPathComponent:u.lastPathComponent];
            [fm removeItemAtPath:dst error:nil];
            NSError* e = nil;
            if (![fm moveItemAtURL:u toURL:[NSURL fileURLWithPath:dst] error:&e]) {
                e = nil;
                [fm copyItemAtURL:u toURL:[NSURL fileURLWithPath:dst] error:&e];
            }
            if (e) { [self alert:@"Couldn't add that file" message:e.localizedDescription]; continue; }
            NSString* ext = dst.pathExtension.lowercaseString;
            if ([ext isEqualToString:@"cue"]) { if (!cue) cue = dst; }
            else if ([@[ @"bin", @"iso", @"img" ] containsObject:ext]) { if (!image) image = dst; }
        }
        // A cue whose track just arrived reads differently now.
        [self.discGame removeAllObjects];
        [self reload];
        NSString* pick = cue ?: image;
        if (pick && [self.discs containsObject:pick]) {
            // Show the game the new disc belongs to, when this app plays it.
            NSString* t = self.discGame[pick];
            for (NSUInteger i = 0; i < self.games.count; i++)
                if (t.length && [self.games[i].tag isEqualToString:t] && [self plays:(NSInteger)i]) self.shown = (NSInteger)i;
            OPGame* g = self.games[self.shown];
            if ([[self discsFor:g] containsObject:pick]) [self remember:pick forGame:g];
            else
                [self alert:@"That disc is another game"
                    message:[NSString stringWithFormat:@"This app plays %@; the disc you added is a game it "
                             "doesn't have.", g.title]];
        }
        [self refresh];
        NSString* chosen = self.picked[self.games[self.shown].tag];
        NSArray* missing = chosen ? [self missingTracks:chosen] : @[];
        if (missing.count)
            [self alert:@"Add the track file too"
                message:[NSString stringWithFormat:@"The cue sheet points at %@. Tap “Set up from your disc” again "
                         "and choose it (you can select the .cue and .bin together).",
                         [missing componentsJoinedByString:@", "]]];
        return;
    }
    NSURL* u = urls.firstObject;
    NSDictionary* a = [fm attributesOfItemAtPath:u.path error:nil];
    if (a.fileSize != kCardSize) {
        [self alert:@"That isn't a memory card"
            message:@"Choose a raw PlayStation memory card file (.mcr, exactly 128 KB), the kind Export makes."];
        [fm removeItemAtURL:u error:nil];
        return;
    }
    NSString* dst = [self cardPath:self.importSlot];
    if ([fm fileExistsAtPath:dst]) {
        NSString* backups = [self.savesDir stringByAppendingPathComponent:@"Backups"];
        [fm createDirectoryAtPath:backups withIntermediateDirectories:YES attributes:nil error:nil];
        NSDateFormatter* f = [NSDateFormatter new];
        f.dateFormat = @"yyyyMMdd-HHmmss";
        NSString* keep = [backups stringByAppendingPathComponent:
            [NSString stringWithFormat:@"%@-card%ld.mcr", [f stringFromDate:NSDate.date], (long)self.importSlot]];
        [fm moveItemAtPath:dst toPath:keep error:nil];
    }
    NSError* e = nil;
    if (![fm moveItemAtURL:u toURL:[NSURL fileURLWithPath:dst] error:&e]) {
        e = nil;
        [fm copyItemAtURL:u toURL:[NSURL fileURLWithPath:dst] error:&e];
    }
    if (e) [self alert:@"Couldn't import the card" message:e.localizedDescription];
    [self refresh];
}

- (void)chooseSlot:(UIButton*)sender {
    UIAlertController* s = [UIAlertController alertControllerWithTitle:@"Import into which card?"
        message:@"The card there now is backed up first." preferredStyle:UIAlertControllerStyleActionSheet];
    for (NSInteger slot = 1; slot <= 2; slot++)
        [s addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"Memory card %ld", (long)slot]
                                              style:UIAlertActionStyleDefault
                                            handler:^(UIAlertAction*) { [self pickFiles:slot]; }]];
    [s addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [self present:s from:sender];
}

- (void)exportCards:(UIButton*)sender {
    NSMutableArray* items = [NSMutableArray array];
    for (NSInteger slot = 1; slot <= 2; slot++)
        if ([NSFileManager.defaultManager fileExistsAtPath:[self cardPath:slot]])
            [items addObject:[NSURL fileURLWithPath:[self cardPath:slot]]];
    if (!items.count) { [self alert:@"No saves yet" message:@"The game makes its memory cards the first time it saves."]; return; }
    [self present:[[UIActivityViewController alloc] initWithActivityItems:items applicationActivities:nil] from:sender];
}

- (void)shareLogs:(UIButton*)sender {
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
    [self present:[[UIActivityViewController alloc] initWithActivityItems:items applicationActivities:nil] from:sender];
}

- (void)present:(UIViewController*)vc from:(UIView*)source {
    UIView* from = source ?: self.view;
    vc.popoverPresentationController.sourceView = from;
    vc.popoverPresentationController.sourceRect = from.bounds;
    [self presentViewController:vc animated:YES completion:nil];
}

- (void)alert:(NSString*)title message:(NSString*)message {
    UIAlertController* a = [UIAlertController alertControllerWithTitle:title message:message
                                                        preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    UIViewController* top = self.presentedViewController ?: self;
    [top presentViewController:a animated:YES completion:nil];
}

// ---- Game controller -------------------------------------------------------

- (void)controllerAppeared {
    for (GCController* pad in GCController.controllers) {
        GCExtendedGamepad* g = pad.extendedGamepad;
        if (!g) continue;
        __weak OPLauncher* me = self;
        g.dpad.up.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me stepGame:-1]; };
        g.dpad.down.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me stepGame:1]; };
        g.leftThumbstick.up.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me stepGame:-1]; };
        g.leftThumbstick.down.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me stepGame:1]; };
        g.leftShoulder.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me stepTab:-1]; };
        g.rightShoulder.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me stepTab:1]; };
        g.buttonA.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me pressMain]; };
        g.buttonX.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) { if (p) [me pressMore]; };
        g.buttonB.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL p) {
            if (p && me.presentedViewController) [me dismissViewControllerAnimated:YES completion:nil];
        };
    }
}

- (void)releaseControllers {
    for (GCController* pad in GCController.controllers) {
        GCExtendedGamepad* g = pad.extendedGamepad;
        if (!g) continue;
        for (GCControllerButtonInput* b in @[ g.dpad.up, g.dpad.down, g.leftThumbstick.up, g.leftThumbstick.down,
                                              g.leftShoulder, g.rightShoulder, g.buttonA, g.buttonX, g.buttonB ])
            b.pressedChangedHandler = nil;
    }
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)stepGame:(NSInteger)step {
    if (self.presentedViewController) return;
    self.tab = OPTabGames;
    self.shown = MAX(0, MIN((NSInteger)self.games.count - 1, self.shown + step));
    [self refresh];
}

- (void)stepTab:(NSInteger)step {
    if (self.presentedViewController) return;
    self.tab = (OPTab)MAX(0, MIN(2, (NSInteger)self.tab + step));
    [self refresh];
}

- (void)pressMain {
    if (self.presentedViewController) return;
    if (self.tab == OPTabGames) [self mainTapped];
    else if (self.tab == OPTabSaves) [self exportCards:nil];
    else [self shareLogs:nil];
}

- (void)pressMore {
    if (self.presentedViewController || self.tab != OPTabGames || ![self plays:self.shown]) return;
    [self pickFiles:0];   // menus can't be opened from a controller; X adds a disc image
}
@end


// Resolution: how many pixels the 3D scene renders at. "" leaves it to openpete.toml (the screen's own
// size by default); otherwise N times the game's original raster, passed as --resolution N at boot.
static NSString* const kResKey = @"OpenPeteResolution";
static NSArray<NSArray*>* resolutionChoices(void) {
    return @[ @[ @"", @"Screen (default)" ], @[ @"1", @"1× original" ], @[ @"2", @"2×" ],
              @[ @"3", @"3×" ], @[ @"4", @"4×" ] ];
}
static NSString* currentResolution(void) {
    return [NSUserDefaults.standardUserDefaults stringForKey:kResKey] ?: @"";
}

@implementation OPLauncher (Resolution)
- (void)updateResolution {
    __weak OPLauncher* me = self;
    NSMutableArray* actions = [NSMutableArray array];
    NSString* now = currentResolution();
    NSString* label = @"Screen";
    for (NSArray* c in resolutionChoices()) {
        UIAction* a = [UIAction actionWithTitle:c[1] image:nil identifier:nil handler:^(UIAction*) {
            [NSUserDefaults.standardUserDefaults setObject:c[0] forKey:kResKey];
            [me updateResolution];
        }];
        BOOL on = [c[0] isEqualToString:now];
        a.state = on ? UIMenuElementStateOn : UIMenuElementStateOff;
        if (on) label = [c[0] length] ? [c[0] stringByAppendingString:@"×"] : @"Screen";
        [actions addObject:a];
    }
    self.resButton.menu = [UIMenu menuWithTitle:@"Resolution" children:actions];
    UIButtonConfiguration* cfg = self.resButton.configuration;
    cfg.title = label;
    self.resButton.configuration = cfg;
}
@end

std::string openpete_ios_launcher_resolution() {
    return currentResolution().UTF8String;
}

std::string openpete_ios_launcher_run(const std::string& games, const std::string& saves,
                                      const std::string& logs) {
    @autoreleasepool {
        OPLauncher* launcher = [OPLauncher new];
        launcher.gamesDir = [NSString stringWithUTF8String:games.c_str()];
        launcher.savesDir = [NSString stringWithUTF8String:saves.c_str()];
        launcher.logsDir = [NSString stringWithUTF8String:logs.c_str()];
        UIWindowScene* scene = nil;
        for (UIScene* candidate in UIApplication.sharedApplication.connectedScenes)
            if ([candidate isKindOfClass:UIWindowScene.class]) { scene = (UIWindowScene*)candidate; break; }
        UIWindow* window = scene ? [[UIWindow alloc] initWithWindowScene:scene]
                                 : [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
        window.rootViewController = launcher;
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
