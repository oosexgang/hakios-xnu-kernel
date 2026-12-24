/*
 * Darwin GSI: darwin-sfshow, the panel through Android's SurfaceFlinger (gsi/host/display.c's "sf" display).
 *
 * Where the launcher cannot have the panel itself -- no DRM device, or one only the vendor's composer may drive (an
 * Exynos's DECON behind fbdev: driven by its ioctls once the composer has gone, it fetches from the composer's freed
 * buffers, and the System MMU's fault panics the phone) -- the picture goes the way Android's own does: a layer of
 * SurfaceFlinger's, above all others, that the vendor's composer puts on the panel as it does every frame of Android's.
 * SurfaceFlinger alone is enough, as for the boot animation: no system_server, no zygote.
 *
 * This is the layer's side, run by app_process as the graphics user (SurfaceFlinger lets that user make layers at the
 * top and switch the display on without asking system_server's permission service, which is not there): the display's
 * token (SurfaceControl's, or DisplayControl's from Android 14 on), its power on, its size from its active mode, a
 * layer of that size made, and its Surface given to the native side (sfshow.c, libdarwin-sfshow.so), which says the
 * size to the launcher on their socket (or why there is no layer) and from then on copies each frame of the machine's
 * into the layer.
 *
 *   app_process /system/bin darwin.SfShow LIB [W H]    darwin-launcher's (display.c sf_open(); its socket on fd 3); W H: the
 *                                                       size to take where SurfaceFlinger does not say one
 */
package darwin;

import android.graphics.PixelFormat;
import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.view.Surface;
import android.view.SurfaceControl;
import java.lang.reflect.Field;
import java.lang.reflect.Method;

public final class SfShow {
	private static native int nativeFail(String error);
	private static native int nativeRun(Surface surface, int width, int height, int millihertz);

	/* the built-in display's token, for brightness() */
	private static IBinder displayToken;
	private static int brightnessSaid;

	/*
	 * The display's brightness through SurfaceFlinger, which has the composer set the panel, as Android's own slider
	 * does (0 to 1 of the panel's range, linear; -1 off): the kernel's backlight driver's (the launcher's
	 * SFSHOW_BRIGHTNESS, sfshow.c). Called from native code.
	 */
	static void brightness(float value) {
		try {
			Method m = SurfaceControl.class.getMethod("setDisplayBrightness", IBinder.class, float.class);
			m.invoke(null, displayToken, value);
		} catch (Throwable e) {
			if (brightnessSaid++ < 2) {
				say("the display's brightness: " + e);
			}
		}
	}

	/*
	 * Every layer composed by SurfaceFlinger's GPU, none handed to the composer: SurfaceFlinger's "disable HW overlays"
	 * (its debug transaction 1008, which the developer options' switch sends; this process is root's, which may send
	 * it). For the display's memory, a buffer taller than a framebuffer may be (sfshow.c, gpu_composition()). Called
	 * from native code.
	 */
	static void gpuComposition() {
		try {
			IBinder sf = (IBinder)Class.forName("android.os.ServiceManager").getMethod("checkService", String.class)
			    .invoke(null, "SurfaceFlinger");
			Parcel data = Parcel.obtain(), reply = Parcel.obtain();
			data.writeInterfaceToken("android.ui.ISurfaceComposer");
			data.writeInt(1);
			final boolean ok = sf != null && sf.transact(1008, data, reply, 0);
			data.recycle();
			reply.recycle();
			say(ok ? "SurfaceFlinger composes every layer by its GPU (the display's memory is no framebuffer's)"
			    : "SurfaceFlinger's composition by its GPU not had");
		} catch (Throwable e) {
			say("SurfaceFlinger's composition by its GPU: " + e);
		}
	}

	private static void say(String s) {
		System.err.println("darwin-sfshow: " + s);
	}

	/* DisplayControl, of system_server's code (Android 14 on): its class from services.jar, its natives loaded */
	private static Class<?> displayControl() throws Exception {
		ClassLoader cl = new dalvik.system.PathClassLoader("/system/framework/services.jar",
		    System.getProperty("java.library.path"), SfShow.class.getClassLoader());
		Class<?> c = Class.forName("com.android.server.display.DisplayControl", true, cl);
		Method load = Runtime.class.getDeclaredMethod("loadLibrary0", Class.class, String.class);
		load.setAccessible(true);
		load.invoke(Runtime.getRuntime(), c, "android_servers");
		return c;
	}

	/*
	 * Services of system_server's a vendor's SurfaceFlinger asks servicemanager for on its main thread, again and again
	 * -- each time waiting 5 s for one that is not there, and compositing nothing meanwhile (the layer's buffers never
	 * given back): Samsung's CustomFrequencyManagerService (its GPIS, the game performance hints). Without Android's
	 * framework, a stand-in for each, which answers every call with nothing.
	 */
	private static final String[] STAND_INS = { "CustomFrequencyManagerService" };

	private static final class StandIn extends Binder {
		@Override
		protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) {
			return true;
		}
	}

	private static void standIns() {
		try {
			Class<?> sm = Class.forName("android.os.ServiceManager");
			Method check = sm.getMethod("checkService", String.class);
			if (check.invoke(null, "activity") != null) {
				return;         /* (the framework is there) */
			}
			Method add = sm.getMethod("addService", String.class, IBinder.class);
			for (String name : STAND_INS) {
				if (check.invoke(null, name) != null) {
					continue;
				}
				try {
					add.invoke(null, name, new StandIn());
					say("a stand-in for " + name);
				} catch (Throwable e) {
					say("no stand-in for " + name + ": " + e.getCause());
				}
			}
		} catch (Throwable e) {
			say("servicemanager: " + e);
		}
	}

	private static long displayId = -1;

	/* the built-in display's token */
	private static IBinder displayToken() {
		try {
			IBinder t = (IBinder) SurfaceControl.class.getMethod("getInternalDisplayToken").invoke(null);
			if (t != null) {
				return t;
			}
		} catch (Throwable e) {
			/* (not after Android 13) */
		}
		for (int k = 0; k < 2; k++) {
			try {
				Class<?> c = k == 0 ? SurfaceControl.class : displayControl();
				long[] ids = (long[]) c.getMethod("getPhysicalDisplayIds").invoke(null);
				if (ids == null || ids.length == 0) {
					continue;
				}
				IBinder t = (IBinder) c.getMethod("getPhysicalDisplayToken", long.class).invoke(null, ids[0]);
				if (t != null) {
					displayId = ids[0];
					return t;
				}
			} catch (Throwable e) {
				/* (SurfaceControl's moved to DisplayControl in Android 14; some vendors kept them) */
			}
		}
		return null;
	}

	private static Object field(Object o, String name) throws Exception {
		Field f = o.getClass().getField(name);
		return f.get(o);
	}

	/* a mode's refresh in millihertz: refreshRate (to Android 13), peakRefreshRate or vsyncRate (14 on); 0 if none */
	private static int millihertz(Object mode) {
		for (String name : new String[] { "refreshRate", "peakRefreshRate", "vsyncRate" }) {
			try {
				return (int) ((Float) field(mode, name) * 1000);
			} catch (Throwable e) {
				/* (the next name) */
			}
		}
		return 0;
	}

	/* the display's active mode: { width, height, millihertz }, or null */
	private static int[] activeMode(IBinder token) {
		try {
			/* Android 12 on: getDynamicDisplayInfo(id), its modes and the active one's id */
			if (displayId >= 0) {
				Object info = SurfaceControl.class.getMethod("getDynamicDisplayInfo", long.class).invoke(null, displayId);
				Object[] modes = (Object[]) field(info, "supportedDisplayModes");
				int active = (Integer) field(info, "activeDisplayModeId");
				for (Object m : modes) {
					if ((Integer) field(m, "id") == active) {
						return new int[] { (Integer) field(m, "width"), (Integer) field(m, "height"), millihertz(m) };
					}
				}
			}
		} catch (Throwable e) {
			say("the display's modes (getDynamicDisplayInfo): " + e);
		}
		try {
			/* Android 10 and 11: getDisplayConfigs(token) and getActiveConfig(token) */
			Object[] configs = (Object[]) SurfaceControl.class.getMethod("getDisplayConfigs", IBinder.class).invoke(null, token);
			int active = (Integer) SurfaceControl.class.getMethod("getActiveConfig", IBinder.class).invoke(null, token);
			Object m = configs[active];
			return new int[] { (Integer) field(m, "width"), (Integer) field(m, "height"), millihertz(m) };
		} catch (Throwable e) {
			/* (not after Android 11) */
		}
		return null;
	}

	public static void main(String[] args) {
		try {
			System.load(args[0]);
		} catch (Throwable e) {
			say("its library " + args[0] + ": " + e);
			System.exit(1);
		}
		standIns();
		IBinder token = displayToken();
		if (token == null) {
			nativeFail("SurfaceFlinger names no built-in display");
			System.exit(1);
		}
		int[] mode = activeMode(token);
		if (mode == null && args.length >= 3) {
			mode = new int[] { Integer.parseInt(args[1]), Integer.parseInt(args[2]), 0 };
		}
		if (mode == null || mode[0] <= 0 || mode[1] <= 0) {
			nativeFail("SurfaceFlinger says no size of its display");
			System.exit(1);
		}
		/* the panel on (POWER_MODE_NORMAL), and lit where SurfaceFlinger sets the brightness */
		try {
			SurfaceControl.class.getMethod("setDisplayPowerMode", IBinder.class, int.class).invoke(null, token, 2);
		} catch (Throwable e) {
			say("the display's power: " + e);
		}
		displayToken = token;
		/*
		 * (the light the kernel's backlight driver starts with -- level 600 through its curve, 333 of 1000 of the
		 * panel's range: bsd/dev/board/backlight.c, backend host -- so that its first word changes nothing, and the
		 * panel is lit meanwhile)
		 */
		brightness(0.333f);
		SurfaceControl sc;
		Surface surface;
		try {
			sc = new SurfaceControl.Builder().setName("darwin").setBufferSize(mode[0], mode[1])
			    .setFormat(PixelFormat.RGBA_8888).setOpaque(true).build();
			new SurfaceControl.Transaction().setLayer(sc, Integer.MAX_VALUE).setVisibility(sc, true).apply();
			surface = new Surface(sc);
		} catch (Throwable e) {
			nativeFail("SurfaceFlinger made no layer: " + e);
			System.exit(1);
			return;
		}
		int r = nativeRun(surface, mode[0], mode[1], mode[2]);
		surface.release();
		sc.release();
		System.exit(r);
	}
}
