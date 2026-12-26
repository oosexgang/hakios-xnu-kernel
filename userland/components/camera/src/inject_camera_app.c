/*
 * libdarwin-camapp.dylib: Camera.app's preview given a size (iOS 26/27; etc/inject.conf names Camera).
 *
 * The preview is an AVSpatialOverCaptureVideoPreviewLayer whose one sublayer shows the session's image queue
 * (contents a CASlotProxy). AVFoundation sizes that sublayer from the over-capture geometry: the wide camera's
 * frame within the ultra wide's, from their base zoom factors -- and there is one camera here, whose camera
 * information has no base zoom factor (cameracaptured's preview stitcher reads it as 0 too). The size came out
 * 0x0 at the layer's centre (a layer dump on com.darwin.layers): the frames
 * reached the image queue about 8 a second, cameracaptured and the window server did their work, and the preview
 * was black. Such a sublayer is given its place here.
 *
 * Which place: the preview layer fills the screen (414x896 points), and the primary capture rect is the part of it that
 * is taken -- Camera gives its aspect ratio and centre (3:4 across the screen between the two bars, for photographs), and
 * the rest shows the over-capture. cameracaptured's preview stitcher would draw the frame into the primary capture rect
 * of a picture of the whole layer; it is passed by (inject_capture.c), and the Preview Scaler after it makes the whole
 * camera's frame 828x1792, whatever its shape. So that picture goes over the primary capture rect, where the frame has
 * its own proportions again. Over the whole layer, as it was at first, a 3:4 frame came out 1.62 times too tall.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { double x, y, w, h; } rect;

static void
say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

static Class preview_class;

static bool
usable(rect r)
{
	return isfinite(r.x) && isfinite(r.y) && isfinite(r.w) && isfinite(r.h) && r.w > 0 && r.h > 0;
}

typedef struct { double x, y; } point;

/*
 * Where in the preview layer LAYER the camera's frame goes: the primary capture rect, worked out as
 * -[AVSpatialOverCaptureVideoPreviewLayer layoutSublayers] does for its dimming overlays -- the largest rect of 1 by the
 * aspect ratio in the bounds, about the centre, whose x is along the layer's height and y along its width (the cameras'
 * orientation). The bounds, where there is none.
 */
static bool
picture_place(id layer, rect *place)
{
	SEL get = sel_registerName("getPrimaryCaptureRectWithCamerasMountedInLandscapeOrientation:center:aspectRatio:uniqueID:");
	rect bounds = ((rect (*)(id, SEL))objc_msgSend)(layer, sel_registerName("bounds"));

	if (!usable(bounds)) {
		return false;
	}
	*place = bounds;
	if (class_respondsToSelector(object_getClass(layer), get)) {
		point centre = { 0, 0 };
		double aspect = 0, w, h;

		((void (*)(id, SEL, BOOL, point *, double *, long long *))objc_msgSend)(layer, get, 1, &centre, &aspect, NULL);
		if (isfinite(centre.x) && isfinite(centre.y) && isfinite(aspect) && centre.x > 0 && centre.x < 1 && centre.y > 0 &&
		    centre.y < 1 && aspect > 0) {
			w = fmin(bounds.w, bounds.h / aspect);
			h = w * aspect;
			*place = (rect){ bounds.x + centre.y * bounds.w - w / 2, bounds.y + centre.x * bounds.h - h / 2, w, h };
		}
	}
	return true;
}

static void (*original_set_bounds)(id, SEL, rect);
static void (*original_set_frame)(id, SEL, rect);

static bool
is_preview(id layer)
{
	for (Class c = object_getClass(layer); c != Nil; c = class_getSuperclass(c)) {
		if (c == preview_class) {
			return true;
		}
	}
	return false;
}

static bool
fix(id self, rect *r, const char *what)
{
	static int told;
	id super;
	rect place;

	if (usable(*r) || preview_class == Nil) {
		return false;
	}
	super = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("superlayer"));
	if (super == nil || !is_preview(super)) {
		return false;
	}
	if (!picture_place(super, &place)) {
		return false;
	}
	if (!told) {
		told = 1;
		say("darwin: Camera: the preview's picture layer was given %s %g,%g %gx%g: %g,%g %gx%g instead\n", what,
		    r->x, r->y, r->w, r->h, place.x, place.y, place.w, place.h);
	}
	*r = place;
	return true;
}

static void
set_bounds(id self, SEL sel, rect r)
{
	if (fix(self, &r, "bounds")) {
		r.x = r.y = 0;          /* (a size alone: the place comes with the preview layer's layout) */
	}
	original_set_bounds(self, sel, r);
}

static void
set_frame(id self, SEL sel, rect r)
{
	(void)fix(self, &r, "frame");
	original_set_frame(self, sel, r);
}

/*
 * And where AVFoundation gives the sublayer no size at all (it stays at its first, 0x0), at the preview layer's layout.
 * A sublayer placed once is this library's to place from then on (`ours`): again at each layout, and when Camera moves
 * the primary capture rect (from photographs' 3:4 to video's 9:16).
 */
static void
stretch(id layer)
{
	static int told;
	SEL set = sel_registerName("setContentsGravity:");
	CFStringRef now = (CFStringRef)((id (*)(id, SEL))objc_msgSend)(layer, sel_registerName("contentsGravity"));

	if (now != NULL && CFEqual(now, CFSTR("resize"))) {
		return;
	}
	if (told < 3) {
		char was[40] = "none";

		told++;
		if (now != NULL) {
			(void)CFStringGetCString(now, was, sizeof(was), kCFStringEncodingUTF8);
		}
		say("darwin: Camera: the preview's picture layer had the gravity %s: resize\n", was);
	}
	((void (*)(id, SEL, CFStringRef))objc_msgSend)(layer, set, CFSTR("resize"));
}

/*
 * The bounds that cover SIZE of the preview: AVFoundation, for which the picture lies at its own size in pixels about the
 * layer's middle, scales the layer by half for the screen's two pixels a point (and may turn it).
 */
static void
through_transform(id layer, rect *size)
{
	struct { double a, b, c, d, tx, ty; } t = ((typeof(t) (*)(id, SEL))objc_msgSend)(layer, sel_registerName("affineTransform"));
	double along = hypot(t.a, t.b), down = hypot(t.c, t.d), w = size->w, h = size->h;

	if (!isfinite(along) || !isfinite(down) || along <= 0 || down <= 0) {
		return;
	}
	if (fabs(t.b) > fabs(t.a)) {    /* a quarter turn: the layer's width goes down the screen */
		w = size->h;
		h = size->w;
	}
	size->w = w / along;
	size->h = h / down;
}

typedef void (*layout_fn)(id, SEL);
static layout_fn original_layouts[2];
static Class layout_classes[2];
static char ours;

static void
fix_sublayers(id self)
{
	static int told;
	rect place;
	id sublayers = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("sublayers"));
	long count = sublayers != nil ? ((long (*)(id, SEL))objc_msgSend)(sublayers, sel_registerName("count")) : 0;

	if (!picture_place(self, &place)) {
		return;
	}
	for (long i = 0; i < count; i++) {
		id sub = ((id (*)(id, SEL, long))objc_msgSend)(sublayers, sel_registerName("objectAtIndex:"), i);
		rect b = ((rect (*)(id, SEL))objc_msgSend)(sub, sel_registerName("bounds"));
		point at = ((point (*)(id, SEL))objc_msgSend)(sub, sel_registerName("position"));
		point centre = { place.x + place.w / 2, place.y + place.h / 2 };
		rect size = { 0, 0, place.w, place.h };

		if (usable(b) && objc_getAssociatedObject(sub, &ours) == nil) {
			continue;
		}
		/*
		 * The whole picture over the whole place: the layer keeps the picture's own proportions otherwise (828x1792,
		 * "resizeAspectFill"), as tall as before and cut off nowhere, over what is above and below the place.
		 */
		stretch(sub);
		through_transform(sub, &size);
		if (usable(b) && b.w == size.w && b.h == size.h && at.x == centre.x && at.y == centre.y) {
			continue;
		}
		if (told < 6) {
			told++;
			say("darwin: Camera: the preview's sublayer %s had bounds %g,%g %gx%g: now %gx%g, which is %gx%g at %g,%g of the "
			    "preview\n", object_getClassName(sub), b.x, b.y, b.w, b.h, size.w, size.h, place.w, place.h, place.x, place.y);
		}
		objc_setAssociatedObject(sub, &ours, sub, OBJC_ASSOCIATION_ASSIGN);
		original_set_bounds(sub, sel_registerName("setBounds:"), size);
		((void (*)(id, SEL, point))objc_msgSend)(sub, sel_registerName("setPosition:"), centre);
	}
}

/*
 * AVFoundation puts the picture layer about the preview's middle and gives it its scale by these two, at the layout but
 * also when the session's image queue changes, which is no layout: after a turn to the front camera the picture stayed
 * there, 37 points too low and its last rows under the buttons.
 */
typedef void (*centre_fn)(id, SEL, long long);
typedef void (*transforms_fn)(id, SEL);
static centre_fn original_centre;
static transforms_fn original_transforms;

static void
centre_sublayer(id self, SEL sel, long long which)
{
	original_centre(self, sel, which);
	fix_sublayers(self);
}

static void
update_transforms(id self, SEL sel)
{
	original_transforms(self, sel);
	fix_sublayers(self);
}

/* every way of moving the primary capture rect goes through this one (AVFCapture, iOS 27.2) */
typedef void (*set_primary_fn)(id, SEL, double, point, double, double, id);
static set_primary_fn original_set_primary;

static void
set_primary(id self, SEL sel, double aspect, point centre, double true_video, double smart_framing, id field)
{
	original_set_primary(self, sel, aspect, centre, true_video, smart_framing, field);
	if (pthread_main_np() != 0) {
		fix_sublayers(self);
	} else {
		((void (*)(id, SEL, SEL, id, BOOL))objc_msgSend)(self, sel_registerName("performSelectorOnMainThread:withObject:waitUntilDone:"),
		    sel_registerName("setNeedsLayout"), nil, 0);
	}
}

static void
layout_0(id self, SEL sel)
{
	original_layouts[0](self, sel);
	fix_sublayers(self);
}

static void
layout_1(id self, SEL sel)
{
	original_layouts[1](self, sel);
	fix_sublayers(self);
}

typedef void (*add_fn)(id, SEL, id);
typedef void (*insert_fn)(id, SEL, id, unsigned);
static add_fn original_add;
static insert_fn original_insert;

static void
add_sublayer(id self, SEL sel, id layer)
{
	original_add(self, sel, layer);
	fix_sublayers(self);
}

static void
insert_sublayer(id self, SEL sel, id layer, unsigned index)
{
	original_insert(self, sel, layer, index);
	fix_sublayers(self);
}

static void
hook_layout(void)
{
	static const char *const names[2] = { "AVCaptureVideoPreviewLayer", "AVSpatialOverCaptureVideoPreviewLayer" };
	static const IMP with[2] = { (IMP)layout_0, (IMP)layout_1 };
	SEL layout = sel_registerName("layoutSublayers");

	for (int i = 0; i < 2; i++) {
		Class c = objc_getClass(names[i]);
		Method m = c != Nil ? class_getInstanceMethod(c, layout) : NULL;

		if (m == NULL) {
			continue;
		}
		/* (a method of its own, or one it inherits: the latter is added to the class, not replaced in CALayer) */
		if (class_addMethod(c, layout, with[i], method_getTypeEncoding(m))) {
			original_layouts[i] = (layout_fn)method_getImplementation(m);
		} else {
			original_layouts[i] = (layout_fn)method_setImplementation(m, with[i]);
		}
		layout_classes[i] = c;
	}
	{
		Class c = objc_getClass("AVSpatialOverCaptureVideoPreviewLayer");
		Method m = c != Nil ? class_getInstanceMethod(c, sel_registerName("_setPrimaryCaptureRectAspectRatio:centerPoint:"
		    "trueVideoTransitionPercentComplete:smartFramingTransitionPercentComplete:smartFramingTransitionTargetFieldOfView:")) : NULL;

		if (m != NULL) {
			original_set_primary = (set_primary_fn)method_setImplementation(m, (IMP)set_primary);
		} else {
			say("darwin: Camera: no primary capture rect to follow: the preview's place changes only at its layout\n");
		}
	}
	{
		Class c = objc_getClass("AVCaptureVideoPreviewLayer");
		Method centre = c != Nil ? class_getInstanceMethod(c, sel_registerName("centerSublayer:")) : NULL;
		Method transforms = c != Nil ? class_getInstanceMethod(c, sel_registerName("_updatePreviewTransforms")) : NULL;

		if (centre != NULL && transforms != NULL) {
			original_centre = (centre_fn)method_setImplementation(centre, (IMP)centre_sublayer);
			original_transforms = (transforms_fn)method_setImplementation(transforms, (IMP)update_transforms);
		} else {
			say("darwin: Camera: no centerSublayer: or _updatePreviewTransforms: the preview is off its place once the camera changes\n");
		}
	}
	{
		Class c = objc_getClass("AVCaptureVideoPreviewLayer");
		SEL add = sel_registerName("addSublayer:"), insert = sel_registerName("insertSublayer:atIndex:");
		Method a = c != Nil ? class_getInstanceMethod(c, add) : NULL, n = c != Nil ? class_getInstanceMethod(c, insert) : NULL;

		if (a != NULL) {
			original_add = (add_fn)method_getImplementation(a);
			if (!class_addMethod(c, add, (IMP)add_sublayer, method_getTypeEncoding(a))) {
				original_add = (add_fn)method_setImplementation(a, (IMP)add_sublayer);
			}
		}
		if (n != NULL) {
			original_insert = (insert_fn)method_getImplementation(n);
			if (!class_addMethod(c, insert, (IMP)insert_sublayer, method_getTypeEncoding(n))) {
				original_insert = (insert_fn)method_setImplementation(n, (IMP)insert_sublayer);
			}
		}
	}
}

__attribute__((constructor))
static void
camera_app_init(void)
{
	const char *name = getprogname();
	Class layer = objc_getClass("CALayer");
	Method bounds, frame;

	if (name == NULL || strcmp(name, "Camera") != 0 || layer == Nil) {
		return;
	}
	preview_class = objc_getClass("AVCaptureVideoPreviewLayer");
	bounds = class_getInstanceMethod(layer, sel_registerName("setBounds:"));
	frame = class_getInstanceMethod(layer, sel_registerName("setFrame:"));
	if (preview_class == Nil || bounds == NULL || frame == NULL) {
		say("darwin: Camera: no AVCaptureVideoPreviewLayer or CALayer setters here: the preview is left alone\n");
		return;
	}
	original_set_bounds = (void (*)(id, SEL, rect))method_setImplementation(bounds, (IMP)set_bounds);
	original_set_frame = (void (*)(id, SEL, rect))method_setImplementation(frame, (IMP)set_frame);
	hook_layout();
	say("darwin: Camera: the preview's picture goes over the primary capture rect\n");
}
