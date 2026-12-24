/*
 * js_test: JavaScriptCore on this processor. Each script's numbers are doubles made JSValues (JSC's jsNumber():
 * FJCVTZS and a CSET of Z on arm64e) and ToInt32's conversions (|0, >>>0); each answer is checked against one worked
 * out apart from JSC (by hand, and by another engine: node gives the same). On a processor without JSCVT (the
 * Cortex-A53 to A78) every FJCVTZS traps and is done by the stub (gsi/stub/a64simd.h) or, before, by the kernel
 * (a64emu.c); the time it prints is the scripts' (Documentation/gsi-internals.md, ARMv8.0).
 */
#include <JavaScriptCore/JavaScriptCore.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static int failures;

static void
check(JSGlobalContextRef ctx, const char *src, const char *want)
{
	JSStringRef s = JSStringCreateWithUTF8CString(src);
	JSValueRef exc = NULL;
	JSValueRef v = JSEvaluateScript(ctx, s, NULL, NULL, 1, &exc);
	char got[256] = "(exception)";
	JSStringRelease(s);
	if (v != NULL) {
		JSStringRef r = JSValueToStringCopy(ctx, v, NULL);
		JSStringGetUTF8CString(r, got, sizeof(got));
		JSStringRelease(r);
	}
	const int ok = strcmp(got, want) == 0;
	failures += !ok;
	printf("js_test: %s  %s = %s%s%s\n", ok ? "ok  " : "FAIL", src, got, ok ? "" : ", not ", ok ? "" : want);
}

int
main(void)
{
	struct timespec t0, t1;
	JSGlobalContextRef ctx = JSGlobalContextCreate(NULL);

	clock_gettime(CLOCK_MONOTONIC, &t0);
	check(ctx, "(2147483648.5|0) + ',' + (-2147483649|0) + ',' + (4294967301.75|0) + ',' + (-0.5|0)",
	    "-2147483648,2147483647,5,0");
	check(ctx, "[1e21|0, Infinity|0, NaN|0, (2**84 + 2**33 + 7)|0, -(2**31)|0].join(',')",
	    "-559939584,0,0,0,-2147483648");
	check(ctx, "[3.0, 3.5, -7.25, 1.5 * 4].map(function (x) { return x; }).join(' ')", "3 3.5 -7.25 6");
	check(ctx, "Object.is(-0, 0 * -1) + ',' + (1 / (0 * -1))", "true,-Infinity");
	/* a loop of doubles that are whole numbers most of the time: a JSValue of each */
	check(ctx, "var s = 0; for (var i = 0; i < 200000; i++) { s = (s + i * 1.5) % 1000003; } s", "760003");
	check(ctx, "var a = new Float64Array(1000); for (var i = 0; i < 1000; i++) a[i] = i / 2; "
	    "var t = 0; for (var j = 0; j < 1000; j++) t = (t + (a[j] | 0)) >>> 0; t", "249500");
	clock_gettime(CLOCK_MONOTONIC, &t1);
	printf("js_test: %s, %ld ms\n", failures ? "FAIL" : "ok", (long)((t1.tv_sec - t0.tv_sec) * 1000 +
	    (t1.tv_nsec - t0.tv_nsec) / 1000000));
	JSGlobalContextRelease(ctx);
	return failures != 0;
}
