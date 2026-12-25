/*
 * What is not implemented refuses out loud: a selector of Metal's that no class here answers is said once, with its
 * caller, and answered with zeros. And the protocols the classes adopt at run time, and Metal's own ivars found by name.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/*
 * One refusal line per (class, selector), then again on powers of two of that pair's count. Per pair and not per call
 * site, because one -forwardInvocation: is the call site of every refused selector of a class; and not on every call,
 * because the window server asked the earlier plug-in for one thing 862 times in a boot and the repetitions pushed
 * the rest of the log out of the loader's window.
 */
void
hm_refusal(id self, SEL sel, const char *how)
{
	static struct {
		Class cls;
		SEL sel;
		unsigned long times;
	} seen[64];
	static unsigned nseen;
	static unsigned long beyond;
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;      /* (encoders of several threads refuse at once) */
	Class cls = object_getClass(self);
	unsigned long *times = NULL, now;
	BOOL past;
	char caller[256];

	os_unfair_lock_lock(&lock);

	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].cls == cls && seen[i].sel == sel) {
			times = &seen[i].times;
			break;
		}
	}
	if (times == NULL && nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].cls = cls;
		seen[nseen].sel = sel;
		times = &seen[nseen].times;
		nseen++;
	}
	if (times == NULL) {
		times = &beyond;
	}
	now = ++*times;
	past = times == &beyond;
	os_unfair_lock_unlock(&lock);
	if ((now & (now - 1)) != 0) {
		return;
	}
	hm_caller(caller, sizeof(caller));
	hm_print("refused: -[%s %s] %s; asked by %s\n", class_getName(cls), sel_getName(sel), how, caller);
	if (now > 1) {
		hm_print("  ... and that is the %lu'th time%s\n", now,
			 past ? ", counting every pair past the 64 this keeps apart" : "");
	}
}

/* --- the catch-all for selectors nobody here answers -------------------------------------------------------- */

/* the type encoding a protocol (or one it adopts) declares for SEL, or NULL */
static const char *
hm_protocol_types(Protocol *protocol, SEL sel, unsigned depth)
{
	struct objc_method_description d = protocol_getMethodDescription(protocol, sel, YES, YES);
	const char *types = d.types;
	unsigned n = 0;
	Protocol *__unsafe_unretained *adopted;

	if (types == NULL) {
		d = protocol_getMethodDescription(protocol, sel, NO, YES);
		types = d.types;
	}
	if (types != NULL || depth > 8) {
		return types;
	}
	adopted = protocol_copyProtocolList(protocol, &n);
	for (unsigned i = 0; i < n && types == NULL; i++) {
		types = hm_protocol_types(adopted[i], sel, depth + 1);
	}
	free(adopted);
	return types;
}

/*
 * The signature of a selector this class does not implement but one of its protocols declares. That is what makes a
 * refusal SAFE to return from: a method returning a struct is handed a hidden pointer to the caller's buffer, one
 * returning a float is read out of d0, and only the declared encoding says which -- a guessed signature would leave
 * the caller reading what happened to be there. <MTLDeviceSPI>'s 337 encodings are in Metal.framework's metadata, so
 * they are found here; a selector of a protocol that is not in this process at all (the AGX bundle's SPIs) has no
 * signature and goes to -doesNotRecognizeSelector: instead, which raises.
 */
NSMethodSignature *
hm_protocol_signature(Class cls, SEL sel)
{
	for (Class c = cls; c != Nil; c = class_getSuperclass(c)) {
		unsigned n = 0;
		Protocol *__unsafe_unretained *protocols = class_copyProtocolList(c, &n);
		const char *types = NULL;

		for (unsigned i = 0; i < n && types == NULL; i++) {
			types = hm_protocol_types(protocols[i], sel, 0);
		}
		free(protocols);
		if (types != NULL) {
			return [NSMethodSignature signatureWithObjCTypes:types];
		}
	}
	return nil;
}

/*
 * A setter no protocol here declares: -setX: (and -setX:y:...) of a later Metal's, sent without -respondsToSelector:.
 * iOS 26 and 27's CoreAnimation sends its command buffers and resources such setters for its accounting
 * (-setResponsibleTaskIDs:count:, -setResponsibleProcess:), and each one raised and ended backboardd at its first
 * frame. A setter returns nothing, so the one thing a guessed signature could get wrong -- where the caller reads the
 * answer from -- does not arise, and this plug-in reads none of the arguments: the signature is void and an integer
 * per argument, the call is refused out loud like any other and nothing is kept. Anything else still raises.
 */
static NSMethodSignature *
hm_setter_signature(SEL sel)
{
	const char *name = sel_getName(sel);
	char types[24] = "v@:";
	size_t args = 0;

	if (strncmp(name, "set", 3) != 0 || !(name[3] >= 'A' && name[3] <= 'Z') || name[strlen(name) - 1] != ':') {
		return nil;
	}
	for (const char *c = name; *c != '\0'; c++) {
		args += *c == ':';
	}
	if (args > sizeof(types) - 4) {
		return nil;
	}
	memset(types + 3, 'q', args);
	types[3 + args] = '\0';
	return [NSMethodSignature signatureWithObjCTypes:types];
}

/* what a selector this file does not implement is answered with: a protocol's declared signature, else a setter's */
NSMethodSignature *
hm_signature(Class cls, SEL sel)
{
	NSMethodSignature *s = hm_protocol_signature(cls, sel);

	return s != nil ? s : hm_setter_signature(sel);
}

/* the refusal itself: the line, then zeros of the declared return width, which is what Metal's own nil-stubs return */
void
hm_forward(id self, NSInvocation *invocation)
{
	NSMethodSignature *signature = [invocation methodSignature];
	NSUInteger length = [signature methodReturnLength];

	hm_refusal(self, [invocation selector], hm_protocol_signature(object_getClass(self), [invocation selector]) != nil
			? "is not implemented in this plug-in; it returns zeros"
			: "is a setter no protocol in this process declares (a newer metal version's); what it sets is not kept");
	if (length > 0) {
		void *zero = calloc(1, length);

		if (zero != NULL) {
			[invocation setReturnValue:zero];
			free(zero);
		}
	}
}

/* a protocol declared on a class at metal: the compiler put the protocol object into this image by the @protocol()
 * reference, so it exists in the process whether or not Metal's own metadata declares it (the public MTLCommandQueue,
 * for one, is declared only in the AGX bundle on this phone, which never loads here) */
void
hm_adopt(Class cls, Protocol *protocol, const char *name)
{
	if (protocol == NULL) {
		hm_print("protocol %s is not in this process; %s cannot declare it\n", name, class_getName(cls));
		return;
	}
	if (!class_conformsToProtocol(cls, protocol) && !class_addProtocol(cls, protocol)) {
		hm_print("class_addProtocol(%s, %s) refused\n", class_getName(cls), name);
	}
}

/* an ivar of Apple's, by name, in the Metal this process runs: never an offset written down */
Ivar
hm_ivar(const char *className, const char *ivarName)
{
	Class cls = objc_getClass(className);

	return cls != Nil ? class_getInstanceVariable(cls, ivarName) : NULL;
}

void
hm_forget_not_taken(struct hm_not_taken *n, enum hm_place place, NSUInteger index)
{
	for (unsigned i = 0; i < n->count; i++) {
		if (n->of[i].place == place && n->of[i].index == index) {
			memmove(&n->of[i], &n->of[i + 1], sizeof(n->of[0]) * (n->count - i - 1));
			n->count--;
			return;
		}
	}
}

void
hm_not_taken(struct hm_not_taken *n, enum hm_place place, NSUInteger index, const char *why, ...)
{
	const unsigned most = sizeof(n->of) / sizeof(n->of[0]);
	va_list args;

	hm_forget_not_taken(n, place, index);
	if (n->count == most) {
		n->of[most - 1].place = HM_FOR_GOOD;
		return;
	}
	n->of[n->count].place = place;
	n->of[n->count].index = index;
	va_start(args, why);
	vsnprintf(n->of[n->count].why, sizeof(n->of[0].why), why, args);
	va_end(args);
	n->count++;
}
