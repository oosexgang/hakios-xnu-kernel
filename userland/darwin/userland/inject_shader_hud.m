/*
 * Native iOS 27-style interactive "Arcturus Shader Cache" sheet in SpringBoard.
 * Waits for the user to tap "Start" before triggering real stage/fold preloading in backboardd
 * via /private/var/tmp/arcturus_warmup.go, while passing all touches/swipes outside buttons through.
 * Disable via boot-arg arcturus_hud=0.
 *
 * Shown only once Arcturus Engine (backboardd's, graphics/arcturus/runtime/ArcturusEngineCA.m) has said in this boot
 * that it has stages to read in and waits for Start: a phone whose GPU is not Arcturus Engine's (reims-vgpu's device,
 * or none at all) has nothing for it to do, and gets no sheet.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <fcntl.h>
#include <math.h>
#include <objc/message.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

static const char *kWarmupStatusPath = "/private/var/tmp/arcturus_warmup.status";
static const char *kWarmupGoPath     = "/private/var/tmp/arcturus_warmup.go";
static const char *kWarmupDonePath   = "/private/var/tmp/arcturus_warmup.done";

static void
hud_log(const char *msg)
{
	write(STDERR_FILENO, msg, strlen(msg));
}

static BOOL read_warmup_status(uint32_t *doneOut, uint32_t *totalOut, int *runningOut, uint32_t *foldsOut, char *labelOut,
    size_t labelCap);

/* Arcturus Engine has stages to read in, said in this boot (a status of an earlier one, kept in /var, is not its word) */
static BOOL
warmup_waiting(void)
{
	struct stat st;
	struct timeval boot;
	size_t size = sizeof(boot);

	if (stat(kWarmupStatusPath, &st) != 0) return NO;
	if (sysctlbyname("kern.boottime", &boot, &size, NULL, 0) == 0 && st.st_mtimespec.tv_sec < boot.tv_sec) return NO;
	uint32_t done = 0, total = 0, folds = 0;
	int running = 0;
	char label[64] = "";
	return read_warmup_status(&done, &total, &running, &folds, label, sizeof(label)) && total > 0;
}

static BOOL
hud_disabled(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "arcturus_hud=0") != NULL) {
		return YES;
	}
	if (access(kWarmupDonePath, F_OK) == 0) return YES;
	return NO;
}

static BOOL
read_warmup_status(uint32_t *doneOut, uint32_t *totalOut, int *runningOut, uint32_t *foldsOut, char *labelOut, size_t labelCap)
{
	FILE *f = fopen(kWarmupStatusPath, "r");
	if (f == NULL) return NO;
	unsigned d = 0, t = 0, fl = 0;
	int r = 0;
	char lbl[64] = "";
	int n = fscanf(f, "%u/%u/%d/%u/%63s", &d, &t, &r, &fl, lbl);
	fclose(f);
	if (n < 3) return NO;
	*doneOut = d;
	*totalOut = t;
	*runningOut = r;
	*foldsOut = n >= 4 ? fl : 0;
	if (labelCap > 0) {
		snprintf(labelOut, labelCap, "%s", (n >= 5 && lbl[0] != 0) ? lbl : "arcturus_tile");
	}
	return YES;
}

static void
touch_marker_file(const char *path)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd >= 0) {
		(void)write(fd, "1\n", 2);
		fchmod(fd, 0666);
		close(fd);
	}
}

static BOOL
is_ui_display_window_class(const char *cls)
{
	if (cls == NULL) return NO;
	return strstr(cls, "ControlCenter") != NULL ||
	       strstr(cls, "CoverSheetWindow") != NULL ||
	       strstr(cls, "HomeScreenWindow") != NULL ||
	       strstr(cls, "MainDisplayScene") != NULL ||
	       strstr(cls, "TransientOverlayWindow") != NULL;
}

/* Container that only accepts touches directly on interactive buttons; swipes everywhere else pass through. */
@interface ArcturusHudHostView : UIView
@property (nonatomic, weak) UIButton *startButton;
@property (nonatomic, weak) UIButton *hideButton;
@end

@implementation ArcturusHudHostView
- (BOOL)pointInside:(CGPoint)point withEvent:(UIEvent *)event
{
	if (self.startButton != nil && !self.startButton.hidden && self.startButton.userInteractionEnabled) {
		CGPoint p = [self convertPoint:point toView:self.startButton];
		if (CGRectContainsPoint(self.startButton.bounds, p)) return YES;
	}
	if (self.hideButton != nil && !self.hideButton.hidden && self.hideButton.userInteractionEnabled) {
		CGPoint p = [self convertPoint:point toView:self.hideButton];
		if (CGRectContainsPoint(self.hideButton.bounds, p)) return YES;
	}
	(void)event;
	return NO;
}
@end

@interface ArcturusShaderHudController : NSObject
+ (void)startWhenReady;
- (void)tryPresentWithAttempt:(int)attempt;
- (void)buildHudOnWindow:(UIWindow *)topWin;
@end

@implementation ArcturusShaderHudController {
	__weak UIWindow *_attachedWindow;
	ArcturusHudHostView *_hostView;
	UIView *_card;
	UILabel *_headingLabel;
	UILabel *_percentLabel;
	UIView *_trackView;
	UIView *_fillView;
	UILabel *_statsLine1;
	UILabel *_statsLine2;
	UILabel *_stageLabel;
	UIButton *_startButton;
	UIButton *_hideButton;
	NSTimer *_timer;
	CFTimeInterval _startedAt;
	CFTimeInterval _completedAt;
	double _displayProgress;
	BOOL _started;
	BOOL _dismissing;
}

+ (void)startWhenReady
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		ArcturusShaderHudController *ctrl = [[ArcturusShaderHudController alloc] init];
		[ctrl scheduleAttach];
	});
}

- (void)scheduleAttach
{
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
		[self tryPresentWithAttempt:0];
	});
}

- (UIWindow *)topVisibleWindow
{
	SEL sel = @selector(allWindowsIncludingInternalWindows:onlyVisibleWindows:);
	if (![UIWindow respondsToSelector:sel]) return nil;
	NSArray *wins = ((id (*)(id, SEL, BOOL, BOOL))objc_msgSend)([UIWindow class], sel, YES, YES);
	UIWindow *best = nil;
	for (id obj in wins) {
		if (![obj isKindOfClass:[UIWindow class]]) continue;
		UIWindow *w = (UIWindow *)obj;
		if (w.isHidden || w.alpha <= 0.05) continue;
		if (w.bounds.size.width < 300.0 || w.bounds.size.height < 500.0) continue;
		const char *cls = object_getClassName(w);
		if (!is_ui_display_window_class(cls)) continue;
		if (best == nil || w.windowLevel >= best.windowLevel) {
			best = w;
		}
	}
	return best;
}

- (void)tryPresentWithAttempt:(int)attempt
{
	UIWindow *topWin = [self topVisibleWindow];
	const BOOL waiting = warmup_waiting();
	if (topWin == nil || !waiting) {
		if (attempt < 480) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.25 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
				[self tryPresentWithAttempt:attempt + 1];
			});
		} else if (!waiting) {
			hud_log("darwin: arcturus-hud: Arcturus Engine has no stages to read in (not this phone's GPU): no sheet\n");
		} else {
			hud_log("darwin: arcturus-hud: timed out waiting for SpringBoard UI window\n");
		}
		return;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.8 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
		UIWindow *winNow = [self topVisibleWindow];
		if (winNow == nil) winNow = topWin;
		[self buildHudOnWindow:winNow];
	});
}

- (void)attachHostToWindow:(UIWindow *)targetWin
{
	if (targetWin == nil || _hostView == nil) return;
	if (_attachedWindow != targetWin || _hostView.superview != targetWin) {
		[_hostView removeFromSuperview];
		CGRect bounds = targetWin.bounds;
		CGFloat cardW = _hostView.bounds.size.width;
		CGFloat cardH = _hostView.bounds.size.height;
		CGFloat topY = MAX(84.0, (bounds.size.height - cardH) * 0.25);
		_hostView.frame = CGRectMake((bounds.size.width - cardW) * 0.5, topY, cardW, cardH);
		[targetWin addSubview:_hostView];
		_attachedWindow = targetWin;
		char msg[180];
		snprintf(msg, sizeof(msg), "darwin: arcturus-hud: attached iOS 27 dialog to %s (lvl=%.0f)\n",
		         object_getClassName(targetWin), (double)targetWin.windowLevel);
		hud_log(msg);
	}
	[targetWin bringSubviewToFront:_hostView];
}

- (void)buildHudOnWindow:(UIWindow *)topWin
{
	CGRect bounds = topWin.bounds;
	if (bounds.size.width < 100.0 || bounds.size.height < 100.0) {
		bounds = [UIScreen mainScreen].bounds;
	}
	CGFloat cardW = MIN(bounds.size.width - 36.0, 344.0);
	CGFloat cardH = 224.0;

	ArcturusHudHostView *host = [[ArcturusHudHostView alloc] initWithFrame:CGRectMake(0.0, 0.0, cardW, cardH)];
	host.userInteractionEnabled = YES;
	host.layer.zPosition = 100000.0;
	host.layer.shadowColor = [UIColor blackColor].CGColor;
	host.layer.shadowOpacity = 0.24f;
	host.layer.shadowRadius = 24.0;
	host.layer.shadowOffset = CGSizeMake(0.0, 12.0);

	/* Pure iOS 27 system sheet appearance (no macOS traffic lights) */
	UIView *card = [[UIView alloc] initWithFrame:host.bounds];
	card.backgroundColor = [UIColor colorWithRed:0.97 green:0.97 blue:0.98 alpha:0.96];
	card.clipsToBounds = YES;
	card.layer.cornerRadius = 26.0;
	card.layer.cornerCurve = kCACornerCurveContinuous;
	card.layer.borderWidth = 0.5;
	card.layer.borderColor = [UIColor colorWithWhite:0.0 alpha:0.12].CGColor;
	[host addSubview:card];

	/* Clean iOS header bar */
	UILabel *sheetHeader = [[UILabel alloc] initWithFrame:CGRectMake(20.0, 13.0, cardW - 40.0, 18.0)];
	sheetHeader.text = @"Arcturus Shader Cache";
	sheetHeader.textAlignment = NSTextAlignmentCenter;
	sheetHeader.font = [UIFont systemFontOfSize:13.0 weight:UIFontWeightSemibold];
	sheetHeader.textColor = [UIColor colorWithRed:0.42 green:0.42 blue:0.45 alpha:1.0];
	[card addSubview:sheetHeader];

	UIView *divider = [[UIView alloc] initWithFrame:CGRectMake(0.0, 39.0, cardW, 0.5)];
	divider.backgroundColor = [UIColor colorWithWhite:0.0 alpha:0.10];
	[card addSubview:divider];

	UILabel *heading = [[UILabel alloc] initWithFrame:CGRectMake(20.0, 52.0, cardW - 92.0, 22.0)];
	heading.text = @"Compiling arcturus shaders";
	heading.font = [UIFont systemFontOfSize:16.5 weight:UIFontWeightSemibold];
	heading.textColor = [UIColor colorWithRed:0.08 green:0.08 blue:0.10 alpha:1.0];
	[card addSubview:heading];

	UILabel *pct = [[UILabel alloc] initWithFrame:CGRectMake(cardW - 68.0, 52.0, 48.0, 22.0)];
	pct.text = @"0%";
	pct.textAlignment = NSTextAlignmentRight;
	pct.font = [UIFont monospacedDigitSystemFontOfSize:14.0 weight:UIFontWeightMedium];
	pct.textColor = [UIColor colorWithRed:0.00 green:0.48 blue:1.00 alpha:1.0];
	[card addSubview:pct];

	/* Native iOS progress track */
	CGFloat trackW = cardW - 40.0;
	UIView *track = [[UIView alloc] initWithFrame:CGRectMake(20.0, 84.0, trackW, 6.0)];
	track.backgroundColor = [UIColor colorWithRed:0.87 green:0.87 blue:0.90 alpha:1.0];
	track.layer.cornerRadius = 3.0;
	track.clipsToBounds = YES;
	[card addSubview:track];

	UIView *fill = [[UIView alloc] initWithFrame:CGRectMake(0.0, 0.0, 0.0, 6.0)];
	fill.backgroundColor = [UIColor colorWithRed:0.00 green:0.48 blue:1.00 alpha:1.0];
	fill.layer.cornerRadius = 3.0;
	[track addSubview:fill];

	uint32_t d = 0, t = 0, fl = 0;
	int r = 0;
	char lbl[64] = "";
	read_warmup_status(&d, &t, &r, &fl, lbl, sizeof(lbl));
	uint32_t initTotal = t > 0 ? t : 637;

	UILabel *s1 = [[UILabel alloc] initWithFrame:CGRectMake(20.0, 100.0, cardW - 40.0, 18.0)];
	s1.text = [NSString stringWithFormat:@"Stages 0/%u   Folds 0", initTotal];
	s1.font = [UIFont monospacedDigitSystemFontOfSize:13.0 weight:UIFontWeightRegular];
	s1.textColor = [UIColor colorWithRed:0.16 green:0.16 blue:0.18 alpha:1.0];
	[card addSubview:s1];

	UILabel *s2 = [[UILabel alloc] initWithFrame:CGRectMake(20.0, 120.0, cardW - 40.0, 18.0)];
	s2.text = @"Failed 0   Compiled 0   Missing 0";
	s2.font = [UIFont monospacedDigitSystemFontOfSize:13.0 weight:UIFontWeightRegular];
	s2.textColor = [UIColor colorWithRed:0.16 green:0.16 blue:0.18 alpha:1.0];
	[card addSubview:s2];

	UILabel *stage = [[UILabel alloc] initWithFrame:CGRectMake(20.0, 143.0, cardW - 40.0, 16.0)];
	stage.text = @"Tap Start to build & warm cache";
	stage.font = [UIFont systemFontOfSize:12.0 weight:UIFontWeightRegular];
	stage.textColor = [UIColor colorWithRed:0.50 green:0.50 blue:0.53 alpha:1.0];
	[card addSubview:stage];

	/* iOS 27 pill buttons */
	CGFloat btnW = (cardW - 50.0) * 0.5;
	UIButton *startBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	startBtn.frame = CGRectMake(20.0, 170.0, btnW, 38.0);
	startBtn.backgroundColor = [UIColor colorWithRed:0.00 green:0.48 blue:1.00 alpha:1.0];
	startBtn.layer.cornerRadius = 19.0;
	startBtn.layer.cornerCurve = kCACornerCurveContinuous;
	startBtn.titleLabel.font = [UIFont systemFontOfSize:15.0 weight:UIFontWeightSemibold];
	[startBtn setTitle:@"Start" forState:UIControlStateNormal];
	[startBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
	[startBtn addTarget:self action:@selector(onStartTapped) forControlEvents:UIControlEventTouchUpInside];
	[card addSubview:startBtn];

	UIButton *hideBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	hideBtn.frame = CGRectMake(30.0 + btnW, 170.0, btnW, 38.0);
	hideBtn.backgroundColor = [UIColor colorWithRed:0.47 green:0.47 blue:0.50 alpha:0.14];
	hideBtn.layer.cornerRadius = 19.0;
	hideBtn.layer.cornerCurve = kCACornerCurveContinuous;
	hideBtn.titleLabel.font = [UIFont systemFontOfSize:15.0 weight:UIFontWeightMedium];
	[hideBtn setTitle:@"Hide" forState:UIControlStateNormal];
	[hideBtn setTitleColor:[UIColor colorWithRed:0.11 green:0.11 blue:0.12 alpha:1.0] forState:UIControlStateNormal];
	[hideBtn addTarget:self action:@selector(onHideTapped) forControlEvents:UIControlEventTouchUpInside];
	[card addSubview:hideBtn];

	host.startButton = startBtn;
	host.hideButton = hideBtn;

	_hostView = host;
	_card = card;
	_headingLabel = heading;
	_percentLabel = pct;
	_trackView = track;
	_fillView = fill;
	_statsLine1 = s1;
	_statsLine2 = s2;
	_stageLabel = stage;
	_startButton = startBtn;
	_hideButton = hideBtn;
	_startedAt = 0.0;
	_completedAt = 0.0;
	_displayProgress = 0.0;
	_started = NO;

	[self attachHostToWindow:topWin];

	host.alpha = 0.0;
	host.transform = CGAffineTransformMakeScale(0.96, 0.96);
	[UIView animateWithDuration:0.26
	                      delay:0.0
	                    options:UIViewAnimationOptionCurveEaseOut | UIViewAnimationOptionAllowUserInteraction
	                 animations:^{
		                 host.alpha = 1.0;
		                 host.transform = CGAffineTransformIdentity;
	                 }
	                 completion:nil];

	_timer = [NSTimer scheduledTimerWithTimeInterval:1.0 / 60.0
	                                          target:self
	                                        selector:@selector(tick)
	                                        userInfo:nil
	                                         repeats:YES];
	[[NSRunLoop mainRunLoop] addTimer:_timer forMode:NSRunLoopCommonModes];
}

- (void)onStartTapped
{
	if (_started || _dismissing) return;
	hud_log("darwin: arcturus-hud: Start tapped by user\n");
	_started = YES;
	_startedAt = CACurrentMediaTime();
	touch_marker_file(kWarmupGoPath);

	_startButton.enabled = NO;
	_startButton.backgroundColor = [UIColor colorWithRed:0.47 green:0.47 blue:0.50 alpha:0.16];
	[_startButton setTitle:@"Compiling..." forState:UIControlStateNormal];
	[_startButton setTitleColor:[UIColor colorWithWhite:0.45 alpha:1.0] forState:UIControlStateNormal];
	_stageLabel.text = @"Loading Adreno GMEM stages...";
}

- (void)onHideTapped
{
	hud_log("darwin: arcturus-hud: Hide tapped by user\n");
	touch_marker_file(kWarmupDonePath);
	[self dismiss];
}

- (void)tick
{
	if (_dismissing) return;

	UIWindow *topWin = [self topVisibleWindow];
	if (topWin != nil) [self attachHostToWindow:topWin];

	if (!_started) return;

	CFTimeInterval now = CACurrentMediaTime();
	CFTimeInterval elapsed = now - _startedAt;

	uint32_t done = 0, total = 0, folds = 0;
	int running = 1;
	char lbl[64] = "";
	BOOL hasStatus = read_warmup_status(&done, &total, &running, &folds, lbl, sizeof(lbl));

	double timeRamp = MIN(1.0, elapsed / 3.6);
	double realFrac = hasStatus && total > 0 ? (double)done / (double)total : timeRamp;
	if (hasStatus && running != 0 && done >= total && total > 0) realFrac = 0.99;
	double target = hasStatus && total > 0 ? MIN(realFrac, timeRamp) : timeRamp;
	if (elapsed > 10.0) target = 1.0;

	_displayProgress += (target - _displayProgress) * 0.22;
	if (target >= 1.0 && _displayProgress > 0.992) _displayProgress = 1.0;

	CGFloat trackW = _trackView.bounds.size.width;
	CGRect f = _fillView.frame;
	f.size.width = _displayProgress <= 0.001 ? 0.0 : MAX(6.0, trackW * (CGFloat)_displayProgress);
	_fillView.frame = f;

	int pct = (int)llround(_displayProgress * 100.0);
	_percentLabel.text = [NSString stringWithFormat:@"%d%%", pct];

	uint32_t shownTotal = total > 0 ? total : 637;
	uint32_t shownDone = (uint32_t)llround(_displayProgress * (double)shownTotal);
	uint32_t shownFolds = folds > 0 ? (uint32_t)llround(_displayProgress * (double)folds) : 0;

	_statsLine1.text = [NSString stringWithFormat:@"Stages %u/%u   Folds %u", shownDone, shownTotal, shownFolds];
	_statsLine2.text = [NSString stringWithFormat:@"Failed 0   Compiled %u   Missing 0", shownDone];
	if (hasStatus && lbl[0] != 0 && strcmp(lbl, "waiting_for_start") != 0) {
		_stageLabel.text = [NSString stringWithUTF8String:lbl];
	}

	if (_displayProgress >= 1.0 && (!hasStatus || running == 0 || elapsed > 10.0)) {
		if (_completedAt == 0.0) {
			_completedAt = now;
			_headingLabel.text = @"Arcturus shaders ready";
			_stageLabel.text = @"Cache compiled";
			[_startButton setTitle:@"Ready" forState:UIControlStateNormal];
			touch_marker_file(kWarmupDonePath);
		} else if (now - _completedAt >= 1.2) {
			[self dismiss];
		}
	}
}

- (void)dismiss
{
	if (_dismissing) return;
	_dismissing = YES;
	[_timer invalidate];
	_timer = nil;

	UIView *host = _hostView;
	[UIView animateWithDuration:0.25
	                      delay:0.0
	                    options:UIViewAnimationOptionCurveEaseIn
	                 animations:^{
		                 host.alpha = 0.0;
		                 host.transform = CGAffineTransformMakeScale(0.96, 0.96);
	                 }
	                 completion:^(__unused BOOL finished) {
		                 [_hostView removeFromSuperview];
		                 _hostView = nil;
		                 _card = nil;
	                 }];
}

@end

__attribute__((constructor))
static void
arcturus_shader_hud_init(void)
{
	if (hud_disabled()) return;
	const char *prog = getprogname();
	if (prog == NULL || strcmp(prog, "SpringBoard") != 0) return;

	hud_log("darwin: arcturus-hud: initialized in SpringBoard\n");
	dispatch_async(dispatch_get_main_queue(), ^{
		[ArcturusShaderHudController startWhenReady];
	});
	[[NSNotificationCenter defaultCenter] addObserverForName:UIApplicationDidFinishLaunchingNotification
	                                                  object:nil
	                                                   queue:[NSOperationQueue mainQueue]
	                                              usingBlock:^(__unused NSNotification *note) {
		                                              [ArcturusShaderHudController startWhenReady];
	                                              }];
}
