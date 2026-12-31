/*
 * Text messages and calls for iOS's applications (modem-engine/ios/phone/inject_phone.m), on a Mac: CoreTelephony's and
 * TelephonyUtilities' own classes, which macOS has too, with their methods replaced as on the phone; the kernel, the alerts and Messages'
 * SMS plug-in are this test. Nothing is sent, called or shown.
 *
 *   phone_inject_test SCENARIO
 */
#include <errno.h>
#include <stddef.h>
#include <sys/types.h>
static int fake_sysctl(const char *name, void *read, size_t *size, void *written, size_t length);
static const char *fake_name = "imagent";
#include <sys/sysctl.h>
#include <unistd.h>
#include <pthread.h>
#include <stdlib.h>
#define sysctlbyname(n, r, s, w, l)     fake_sysctl(n, r, s, w, l)
#define getprogname()                   fake_name
#define usleep(us)                      ((void)(us))
#define pthread_create(t, a, f, c)      ((void)(t), (void)(f), 1)       /* the test's own turns are the pump's */
#define PHONE_ALERTS_OF_A_TEST
#import <CoreFoundation/CoreFoundation.h>
typedef CFMutableDictionaryRef alert_t;
static alert_t alert_create(CFAllocatorRef, CFTimeInterval, CFOptionFlags, SInt32 *, CFDictionaryRef);
static SInt32 alert_receive(alert_t, CFTimeInterval, CFOptionFlags *);
static SInt32 alert_update(alert_t, CFTimeInterval, CFOptionFlags, CFDictionaryRef);
static SInt32 alert_cancel(alert_t);
#include "../modem-engine/ios/phone/inject_phone.m"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the kernel --------------------------------------------------------------------------------------------------- */

static struct darwin_sms_message come[32];
static unsigned come_count, done_count;
static bool taken[32];
static struct darwin_sms_request gone[64];
static unsigned gone_count, answered_count;
static struct darwin_sms_answer answers[64];
static uint32_t refuse_from = ~0u;              /* the messages sent from this one on are refused */
static struct darwin_calls on;
static char commanded[64];
static int network;

static int
fake_sysctl(const char *name, void *read, size_t *size, void *written, size_t length)
{
	const uint32_t after = written != NULL && length == 4 ? *(const uint32_t *)written : 0;
	const void *from = NULL;
	size_t n = 0;

	if (strcmp(name, "kern.darwin.sms_in") == 0) {
		for (unsigned i = 0; i < come_count && from == NULL; i++) {
			if (come[i].sequence > after && !taken[i]) {
				from = &come[i], n = sizeof(come[i]);
			}
		}
	} else if (strcmp(name, "kern.darwin.sms_done") == 0) {
		CHECK(after >= 1 && after <= come_count && !taken[after - 1], "done with %u", after);
		taken[after - 1] = true;
		done_count++;
	} else if (strcmp(name, "kern.darwin.sms_send") == 0) {
		CHECK(length == sizeof(gone[0]) && gone_count == answered_count, "one at a time");
		memcpy(&gone[gone_count++], written, length);
	} else if (strcmp(name, "kern.darwin.sms_sent") == 0) {
		if (after < answered_count) {
			from = &answers[after], n = sizeof(answers[0]);
		}
	} else if (strcmp(name, "kern.darwin.calls") == 0) {
		from = &on, n = sizeof(on);
	} else if (strcmp(name, "kern.darwin.call_ctrl") == 0) {
		CHECK(length < sizeof(commanded), "%zu", length);
		memcpy(commanded, written, length);
		commanded[length] = 0;
	} else if (strcmp(name, "kern.darwin.cellular_registered") == 0) {
		from = &network, n = sizeof(network);
	} else if (strcmp(name, "kern.darwin.cellular_number") == 0) {
		errno = ENOENT;
		return -1;
	} else {
		CHECK(0, "%s", name);
	}
	if (read != NULL && size != NULL) {
		memcpy(read, from != NULL ? from : "", n);
		*size = n;
	}
	return 0;
}

static void
modem_answers(void)
{
	while (answered_count < gone_count) {
		const unsigned i = answered_count++;

		answers[i] = (struct darwin_sms_answer){ .sequence = i + 1, .token = gone[i].token, .sent = i < refuse_from, .error = i < refuse_from ? 0 : 54 };
	}
}

/* what comes: the user data of a message written as one to send, from NUMBER */
static void
comes(NSString *text, const char *number, uint8_t reference, unsigned only)
{
	uint16_t units[1000];
	struct phone_split split;
	uint8_t tpdu[PHONE_TPDU_MAX];
	size_t n;

	[text getCharacters:units range:NSMakeRange(0, text.length)];
	CHECK(phone_split_begin(&split, units, text.length, reference), "split");
	while ((n = phone_sms_write(&split, number, tpdu)) != 0) {
		struct darwin_sms_message *const m = &come[come_count];
		const size_t address = 4 + (tpdu[2] + 1u) / 2;
		static const uint8_t time[] = { 0x62, 0x21, 0x03, 0x02, 0x10, 0x00, 0x80 };

		if (only != 0 && split.part != only) {
			continue;
		}
		m->tpdu[0] = tpdu[0] & 0x40;
		memcpy(m->tpdu + 1, tpdu + 2, address);
		memcpy(m->tpdu + 1 + address, time, 7);
		memcpy(m->tpdu + 8 + address, tpdu + address + 2, n - address - 2);
		m->length = (uint32_t)(n + 6);
		m->sequence = ++come_count;
	}
}

/* ---- the alerts --------------------------------------------------------------------------------------------------- */

static NSDictionary *shown_words;
static unsigned shown_count, cancelled;
static int touch = -1;                          /* the button somebody presses next */

static alert_t
alert_create(CFAllocatorRef a, CFTimeInterval t, CFOptionFlags f, SInt32 *error, CFDictionaryRef words)
{
	shown_words = (__bridge NSDictionary *)words;
	shown_count++;
	return CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
}

static SInt32
alert_update(alert_t alert, CFTimeInterval t, CFOptionFlags f, CFDictionaryRef words)
{
	shown_words = (__bridge NSDictionary *)words;
	return 0;
}

static SInt32
alert_cancel(alert_t alert)
{
	cancelled++;
	shown_words = nil;
	return 0;
}

static SInt32
alert_receive(alert_t alert, CFTimeInterval t, CFOptionFlags *answer)
{
	if (touch < 0) {
		return -1;
	}
	*answer = (CFOptionFlags)touch;
	touch = -1;
	shown_words = nil;
	return 0;
}

/* ---- Messages' plug-in --------------------------------------------------------------------------------------------- */

@interface CTMessageCenter : NSObject
+ (instancetype)sharedMessageCenter;
- (NSArray *)allIncomingMessages;
- (CTMessage *)incomingMessageWithId:(unsigned)number;
- (void)acknowledgeIncomingMessageWithId:(unsigned)number;
- (struct ct_error)send:(CTMessage *)message;
@end
@interface CTMessage (test)
- (void)addPhoneRecipient:(CTPhoneNumber *)number;
- (NSDate *)date;
@end

static NSMutableArray<NSNumber *> *told;
static NSMutableArray<NSString *> *results;
@interface FakeSession : NSObject
@end
@implementation FakeSession
- (void)smsMessageReceived:(id)context msgID:(long long)number
{
	CHECK(context != nil, "a SIM");
	[told addObject:@(number)];
}
- (void)postSMSMessageSent:(id)context success:(BOOL)success messageID:(long long)number err1:(long long)first err2:(long long)second
{
	[results addObject:[NSString stringWithFormat:@"%lld %d %lld", number, success, second]];
}
@end

static CTMessageCenter *
centre(void)
{
	/* (its own start would look for CommCenter) */
	static CTMessageCenter *one;

	one = one ?: class_createInstance(NSClassFromString(@"CTMessageCenter"), 0);
	return one;
}

static void
turns(unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		@autoreleasepool {
			pump_once();
			CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, false);
		}
	}
}

static void
begin(void)
{
	told = [NSMutableArray array];
	results = [NSMutableArray array];
	darwin_phone_init();
}

static FakeSession *
plug_in(void)
{
	FakeSession *const session = [[FakeSession alloc] init];

	sms_session = session;
	CHECK([centre() allIncomingMessages].count == 0 && sms_ready, "it takes messages now");
	return session;
}

static NSString *
text_of(CTMessage *message)
{
	CHECK(message.items.count == 1, "%lu items", (unsigned long)message.items.count);
	return [[NSString alloc] initWithData:((CTMessagePart *)message.items.firstObject).data encoding:NSUTF8StringEncoding];
}

static void
receive(void)
{
	NSString *const lengthy = [@"" stringByPaddingToLength:200 withString:@"Привет 😀 " startingAtIndex:0];
	FakeSession *session;
	CTMessage *m;

	begin();
	comes(@"Ваш код 1234", "+380441234567", 0, 0);
	turns(3);
	CHECK(told.count == 0 && done_count == 0, "nobody is there to take it");
	session = plug_in();
	turns(2);
	CHECK(told.count == 1, "%lu", (unsigned long)told.count);
	m = [centre() incomingMessageWithId:told[0].unsignedIntValue];
	CHECK([text_of(m) isEqual:@"Ваш код 1234"] && [m.sender.canonicalFormat isEqual:@"+380441234567"] && m.messageType == 1, "%s",
	    text_of(m).UTF8String);
	CHECK(m.date.timeIntervalSince1970 == 1798588800 + 3600 * 18 + 60, "30.12.2026 20:01 +2: %f", m.date.timeIntervalSince1970);
	CHECK(done_count == 0, "the modem has it still");
	[centre() acknowledgeIncomingMessageWithId:told[0].unsignedIntValue];
	CHECK(done_count == 1 && taken[0] && [centre() incomingMessageWithId:told[0].unsignedIntValue] == nil, "and now not");
	/* one in parts, the last first */
	comes(lengthy, "112", 9, 3);
	comes(lengthy, "112", 9, 1);
	turns(2);
	CHECK(told.count == 1 && done_count == 1, "not whole");
	comes(lengthy, "112", 9, 1);
	comes(lengthy, "112", 9, 2);
	turns(2);
	CHECK(told.count == 2 && done_count == 2, "whole, and the part that came twice is dropped: %lu %u", (unsigned long)told.count, done_count);
	CHECK([text_of([centre() incomingMessageWithId:told[1].unsignedIntValue]) isEqual:lengthy], "in its order");
	[centre() acknowledgeIncomingMessageWithId:told[1].unsignedIntValue];
	CHECK(done_count == 5, "all its parts: %u", done_count);
	turns(5);
	CHECK(told.count == 2, "each once");
	(void)session;
}

static CTMessage *
message_to(NSArray<NSString *> *numbers, NSString *text, unsigned number)
{
	CTMessage *const m = [[NSClassFromString(@"CTMessage") alloc] initWithDate:[NSDate date]];

	m.messageType = 1;
	m.messageId = number;
	for (NSString *one in numbers) {
		[m addPhoneRecipient:[NSClassFromString(@"CTPhoneNumber") phoneNumberWithDigits:one countryCode:nil]];
	}
	(void)[m addText:text];
	return m;
}

static void
sending(void)
{
	FakeSession *session;
	struct ct_error error;

	begin();
	session = plug_in();
	error = [centre() send:message_to(@[ @"+380441234567" ], @"hellohello", 71)];
	CHECK(error.domain == 0 && error.error == 0, "%d %d", error.domain, error.error);
	turns(3);
	CHECK(gone_count == 1 && gone[0].tpdu[0] == 1 && gone[0].tpdu[2] == 12 && results.count == 0, "one, and no answer yet");
	modem_answers();
	turns(2);
	CHECK([results isEqual:(@[ @"71 1 0" ])], "%s", results.description.UTF8String);
	/* long, to two, and refused on the way */
	refuse_from = 5;
	error = [centre() send:message_to(@[ @"112", @"113" ], [@"" stringByPaddingToLength:400 withString:@"abc" startingAtIndex:0], 72)];
	(void)[centre() send:message_to(@[ @"114" ], @"next", 73)];
	for (unsigned i = 0; i < 20; i++) {
		turns(1);
		modem_answers();
	}
	CHECK(gone_count == 1 + 5 + 1, "the rest of it is not sent: %u", gone_count);
	CHECK([results isEqual:(@[ @"71 1 0", @"72 0 54", @"73 0 54" ])], "%s", results.description.UTF8String);
	CHECK([centre() send:message_to(@[ @"me@example.com" ], @"x", 74)].domain != 0 && [centre() send:message_to(@[], @"x", 75)].domain != 0, "to nobody");
	{
		CTMessage *const picture = message_to(@[ @"112" ], @"x", 76);

		picture.messageType = 2;
		CHECK([centre() send:picture].domain != 0, "MMS");
	}
	(void)session;
}

static void
calls(void)
{
	on.there = 1;
	begin();
	turns(2);
	CHECK(shown_count == 0, "quiet");
	on.count = 1;
	on.call[0] = (struct darwin_call){ .id = 3, .state = DARWIN_CALL_INCOMING, .number = "+49301234" };
	turns(2);
	CHECK(shown_count == 1 && [shown_words[@"AlertHeader"] isEqual:@"+49301234"] && [shown_words[@"AlternateButtonTitle"] isEqual:@"Decline"],
	    "%s", shown_words.description.UTF8String);
	touch = 3;                              /* the screen was locked: no answer */
	turns(2);
	CHECK(commanded[0] == 0 && shown_count == 2, "shown again");
	touch = 0;
	turns(1);
	CHECK(strcmp(commanded, "answer=3") == 0, "%s", commanded);
	on.call[0].state = DARWIN_CALL_TALKING;
	turns(2);
	CHECK([shown_words[@"DefaultButtonTitle"] isEqual:@"End"] && shown_words[@"AlternateButtonTitle"] == nil, "%s", shown_words.description.UTF8String);
	/* another comes in: it wants a word first */
	on.count = 2;
	on.call[1] = (struct darwin_call){ .id = 4, .state = DARWIN_CALL_WAITING, .hidden = 1, .number = "+1" };
	turns(2);
	CHECK([shown_words[@"AlertHeader"] isEqual:@"No Caller ID"], "%s", shown_words.description.UTF8String);
	touch = 1;
	turns(1);
	CHECK(strcmp(commanded, "end=4") == 0, "%s", commanded);
	on.count = 1;
	turns(2);
	touch = 0;
	turns(1);
	CHECK(strcmp(commanded, "end=3") == 0, "%s", commanded);
	on.count = 0;
	turns(2);
	CHECK(shown_words == nil, "over");
	on.refused = 1;
	on.refused_error = 91;
	turns(3);
	CHECK([shown_words[@"AlertHeader"] isEqual:@"Call Failed"], "%s", shown_words.description.UTF8String);
}

/* a number dialled goes to the modem, and one that is not the modem's to call goes where it went */
@interface FakeRequest : NSObject
@property (nonatomic, copy) NSString *value;
@property (nonatomic) BOOL isTelephonyProvider, isVideo;
@end
@implementation FakeRequest
- (id)handle { return self; }
- (id)provider { return self; }
@end
static unsigned went_on;
static id before(id self, SEL _cmd, id request) { went_on++; return nil; }

static void
dialling(void)
{
	FakeRequest *const request = [[FakeRequest alloc] init];
	__block unsigned said = 0;
	id tu;

	fake_name = "MobilePhone";
	begin();
	CHECK(before_dial != NULL && before_dial_later[0] != NULL && before_dial_later[1] != NULL && before_dial_later[2] != NULL, "all are there");
	before_dial = before;
	tu = class_createInstance(NSClassFromString(@"TUCallCenter"), 0);
	request.value = @"+380 (44) 123-45-67";
	request.isTelephonyProvider = YES;
	(void)our_dial(tu, @selector(dialWithRequest:), request);
	CHECK(went_on == 1 && commanded[0] == 0, "no modem: as ever");
	on.there = 1;
	(void)our_dial(tu, @selector(dialWithRequest:), request);
	CHECK(went_on == 1 && strcmp(commanded, "dial=+380441234567") == 0, "%s", commanded);
	commanded[0] = 0;
	((void (*)(id, SEL, id, void (^)(id, id)))objc_msgSend)(tu, @selector(launchAppForDialRequest:completion:), request, ^(id a, id b) {
		CHECK(a == nil && b == nil, "no error");
		said++;
	});
	CHECK(strcmp(commanded, "dial=+380441234567") == 0 && said == 1, "%s", commanded);
	commanded[0] = 0;
	request.isVideo = YES;
	(void)our_dial(tu, @selector(dialWithRequest:), request);
	request.isVideo = NO;
	request.isTelephonyProvider = NO;
	(void)our_dial(tu, @selector(dialWithRequest:), request);
	CHECK(went_on == 3 && commanded[0] == 0, "FaceTime's");
}

/* a SIM is named where there was none, while the modem has a network */
static void
sim(void)
{
	CTXPCServiceSubscriptionInfo *const none = [[NSClassFromString(@"CTXPCServiceSubscriptionInfo") alloc] init];
	CTXPCServiceSubscriptionInfo *info;

	begin();
	CHECK(with_our_sim(none) == none, "no network: none");
	network = 1;
	info = with_our_sim(none);
	CHECK(info.subscriptions.count == 1 && info.subscriptions[0] == our_context(), "ours");
	CHECK([[our_context() valueForKey:@"slotID"] intValue] == 1 && [[our_context() valueForKey:@"isSimGood"] boolValue], "in slot 1");
	CHECK(with_our_sim(info) == info, "one that is there is left");
	CHECK([with_our_sim(nil) subscriptions].count == 1, "and where CommCenter said nothing at all");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "receive", receive }, { "sending", sending }, { "calls", calls }, { "dialling", dialling }, { "sim", sim },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			@autoreleasepool {
				scenarios[i].run();
			}
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
