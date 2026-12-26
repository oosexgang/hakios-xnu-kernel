/*
 * darwin-gnssd: the satellite navigation receiver of the phone Darwin runs on as a process of Linux (gsi), through
 * Android's GNSS HAL (osfmk/gsi/gsi_gnss.h).
 *
 * darwin-launcher runs it with app_process (CLASSPATH its dex), its end of their socket on GSI_GNSS_GNSSD_FD. Android's
 * own location service is system_server's, which the GSI does not run; this does what its GnssNative does, the HAL's
 * half of it: a callback of its own set on the HAL, a session (standalone, a fix a second) started when gpsd starts one
 * and stopped a minute after gpsd stops it (locationd's sessions are a few seconds long, and a receiver stopped between
 * them never gets the satellites), the time injected when the HAL asks for it, the position locationd knows injected
 * too. The callback's fixes and its satellites (those used in the fix, those in view) go to the kernel.
 *
 * The HAL is whichever the vendor has, tried in this order:
 *   HIDL  IGnss@1.0 over hwbinder, which every HIDL GNSS HAL serves (the 2.x ones too). Its parcels are read and written
 *         with the framework's hidden android.os.HwParcel (stubs/ declares it for the compiler alone). A callback answers
 *         what any HIDL object answers (IBase: its descriptors, ping), and every call that is not one-way.
 *   AIDL  android.hardware.gnss.IGnss/default, version 2 on (Android 13's vendors on; version 1, Android 12's, has no
 *         session of its own and comes with a HIDL 2.1 HAL). Calls by transaction number, in IGnss.aidl's order, which
 *         only ever grows at its end (setCallback 1, start 14, stop 15, injectTime 16, injectLocation 17,
 *         setPositionMode 20, startSvStatus 23 from version 3); the callback's in IGnssCallback.aidl's (gnssSvStatusCb 3,
 *         gnssLocationCb 4, gnssRequestTimeCb 9, gnssRequestLocationCb 10). Parcelables are stable AIDL's: a non-null
 *         mark, then their size (itself included) and their fields. The callback is marked VINTF-stable, as a
 *         @VintfStability stub marks itself, or the vendor's HAL could not call it; it says it is version 2.
 *
 *   darwin-gnssd           (darwin-launcher's)
 *   darwin-gnssd -t [SECONDS]   (by hand, as root, Android's framework stopped: a session, its fixes printed)
 */
package darwin;

import android.os.Binder;
import android.os.HwBinder;
import android.os.HwBlob;
import android.os.HwParcel;
import android.os.IBinder;
import android.os.IHwBinder;
import android.os.IHwInterface;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;

import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;

public final class Gnssd {
	/* osfmk/gsi/gsi_gnss.h */
	static final int GSI_GNSS_MAGIC = 0x314e5347, GSI_GNSS_HELLO = 1, GSI_GNSS_RUN = 2, GSI_GNSS_HINT = 3, GSI_GNSS_FIX = 4, GSI_GNSS_SATS = 5;
	static final int MSG = 72;
	static final int HAS_ALT = 1, HAS_VACC = 2, HAS_SPEED = 4, HAS_COURSE = 8, HAS_UTC = 16;
	/* GnssLocationFlags, HIDL's and AIDL's alike */
	static final int LOC_LAT_LONG = 0x1, LOC_ALTITUDE = 0x2, LOC_SPEED = 0x4, LOC_BEARING = 0x8, LOC_HACC = 0x10,
	    LOC_VACC = 0x20;
	static final int SV_USED_IN_FIX = 4;

	static final long LINGER_MS = 60_000;

	/* the HAL, HIDL's or AIDL's */
	interface Hal {
		String name();
		int version();                          /* HELLO's: HIDL major * 10 + minor; AIDL 100 + its version */
		boolean setCallback();
		boolean setPositionMode();              /* standalone, a fix a second */
		boolean start();
		boolean stop();
		void injectTime(long timeMs, long elapsedMs, int uncertaintyMs);
		void injectLocation(double lat, double lon, float accuracy);
	}

	static Hal hal;
	static FileOutputStream out;
	static boolean testing;
	static volatile boolean running;
	static volatile long stopAt;
	static long fixes;
	static int lastUsed = -1, lastSeen = -1;


	/*
	 * An AIDL HAL's service: waited for (30 s at most) where the device's VINTF manifest declares it -- in the GSI this
	 * starts with Android's HALs, which register as they come up (the Sensors HAL a few seconds after, finding its
	 * sensors) -- else asked once.
	 */
	static IBinder declaredService(String name) throws Exception {
		final Class<?> sm = Class.forName("android.os.ServiceManager");
		final java.lang.reflect.Method check = sm.getMethod("checkService", String.class);
		boolean declared = false;
		try {
			declared = (Boolean)sm.getMethod("isDeclared", String.class).invoke(null, name);
		} catch (NoSuchMethodException e) {
			/* (before Android 11: no AIDL HALs) */
		}
		for (int i = 0; ; i++) {
			final IBinder b = (IBinder)check.invoke(null, name);
			if (b != null || !declared || i == 120) {
				if (b == null && declared) {
					say(name + " declared, not there after 30 s");
				}
				return b;
			}
			SystemClock.sleep(250);
		}
	}
	static void say(String s) {
		System.err.println("darwin-gnssd: " + s);
	}

	/* --- to the kernel ----------------------------------------------------------------------------------------- */

	/* (its own lock, not the sessions': the HAL may call back while a call of ours into it is waiting) */
	static final Object sending = new Object();

	static void send(int op, int a0, int a1, double lat, double lon, float alt, float hacc, float vacc, float speed,
	    float course, int has, long utc) {
		if (testing || out == null) {
			return;
		}
		ByteBuffer b = ByteBuffer.allocate(MSG).order(ByteOrder.LITTLE_ENDIAN);
		b.putInt(GSI_GNSS_MAGIC).putInt(op).putInt(a0).putInt(a1);
		b.putLong(Double.doubleToRawLongBits(lat)).putLong(Double.doubleToRawLongBits(lon));
		b.putFloat(alt).putFloat(hacc).putFloat(vacc).putFloat(speed).putFloat(course);
		b.putInt(has).putLong(utc).putInt(0).putInt(0);
		synchronized (sending) {
			try {
				out.write(b.array());
			} catch (IOException e) {
				say("darwin-launcher is gone: " + e.getMessage());
				System.exit(0);
			}
		}
	}

	/* a fix, from either HAL's callback: GnssLocationFlags and its numbers */
	static void location(int flags, double lat, double lon, double alt, double speed, double bearing, double hacc,
	    double vacc, long utc) {
		if ((flags & LOC_LAT_LONG) == 0) {
			return;
		}
		int has = HAS_UTC;
		has |= (flags & LOC_ALTITUDE) != 0 ? HAS_ALT : 0;
		has |= (flags & LOC_VACC) != 0 ? HAS_VACC : 0;
		has |= (flags & LOC_SPEED) != 0 ? HAS_SPEED : 0;
		has |= (flags & LOC_BEARING) != 0 ? HAS_COURSE : 0;
		fixes++;
		if (testing || fixes == 1 || fixes % 300 == 0) {
			say(String.format("fix %d: %s, %.0f m, %.1f m/s, used %d of %d", fixes,
			    testing ? String.format("%.6f %.6f", lat, lon) : "(position not logged)",
			    (flags & LOC_HACC) != 0 ? hacc : -1.0, speed, lastUsed, lastSeen));
		}
		send(GSI_GNSS_FIX, 0, 0, lat, lon, (float)alt, (flags & LOC_HACC) != 0 && hacc > 0 ? (float)hacc : 100f,
		    (flags & LOC_VACC) != 0 && vacc > 0 ? (float)vacc : 0f, (float)speed, (float)bearing, has, utc);
	}

	static void satellites(int used, int seen) {
		if (used == lastUsed && seen == lastSeen) {
			return;
		}
		lastUsed = used;
		lastSeen = seen;
		if (testing) {
			say("satellites: " + used + " used of " + seen + " in view");
		}
		send(GSI_GNSS_SATS, used, seen, 0, 0, 0, 0, 0, 0, 0, 0, 0);
	}

	static void requestedTime() {
		new Thread(() -> hal.injectTime(System.currentTimeMillis(), SystemClock.elapsedRealtime(), 1000)).start();
	}

	/* --- HIDL: IGnss@1.0 ------------------------------------------------------------------------------------- */

	static final class Hidl implements Hal {
		static final String IGNSS = "android.hardware.gnss@1.0::IGnss";
		static final String ICALLBACK = "android.hardware.gnss@1.0::IGnssCallback";
		static final String IBASE = "android.hidl.base@1.0::IBase";
		/* IGnss@1.0's methods, in IGnss.hal's order; IGnssCallback@1.0's; IBase's (B_PACK_CHARS(0x0f, ...)) */
		static final int SET_CALLBACK = 1, START = 2, STOP = 3, INJECT_TIME = 5, INJECT_LOCATION = 6, SET_POSITION_MODE = 8;
		static final int CB_LOCATION = 1, CB_SV_STATUS = 3, CB_REQUEST_TIME = 8;
		static final int B_CHAIN = 0x0f43484e, B_DESCRIPTOR = 0x0f445343;
		static final int FLAG_ONEWAY = 1;

		final IHwBinder gnss;
		final int version;
		final Callback callback = new Callback();

		Hidl(IHwBinder gnss, int version) {
			this.gnss = gnss;
			this.version = version;
		}

		static Hidl find() {
			final String[] versions = { "2.1", "2.0", "1.1", "1.0" };
			for (String v : versions) {
				try {
					/* (waited for where the manifest declares it: the GSI starts with Android's HALs) */
					if (HwBinder.getService("android.hardware.gnss@" + v + "::IGnss", "default", true) != null) {
						return new Hidl(HwBinder.getService(IGNSS, "default"), (v.charAt(0) - '0') * 10 + (v.charAt(2) - '0'));
					}
				} catch (Exception e) {
					/* (not this one) */
				}
			}
			return null;
		}

		interface Args {
			void write(HwParcel p);
		}

		/* a call: its bool answer (false where it failed) */
		boolean call(int code, Args args) {
			HwParcel req = new HwParcel(), reply = new HwParcel();

			req.writeInterfaceToken(IGNSS);
			if (args != null) {
				args.write(req);
			}
			try {
				gnss.transact(code, req, reply, 0);
				reply.verifySuccess();
				req.releaseTemporaryStorage();
				return reply.readBool();
			} catch (Exception e) {
				say("IGnss@1.0 call " + code + ": " + e);
				return false;
			} finally {
				reply.release();
			}
		}

		public String name() {
			return "HIDL " + version / 10 + "." + version % 10;
		}

		public int version() {
			return version;
		}

		public boolean setCallback() {
			return call(SET_CALLBACK, p -> p.writeStrongBinder(callback));
		}

		public boolean setPositionMode() {
			return call(SET_POSITION_MODE, p -> {
				p.writeInt8((byte)0);   /* STANDALONE */
				p.writeInt32(0);        /* PERIODIC */
				p.writeInt32(1000);     /* a fix a second */
				p.writeInt32(0);
				p.writeInt32(0);
			});
		}

		public boolean start() {
			return call(START, null);
		}

		public boolean stop() {
			return call(STOP, null);
		}

		public void injectTime(long timeMs, long elapsedMs, int uncertaintyMs) {
			call(INJECT_TIME, p -> {
				p.writeInt64(timeMs);
				p.writeInt64(elapsedMs);
				p.writeInt32(uncertaintyMs);
			});
		}

		public void injectLocation(double lat, double lon, float accuracy) {
			call(INJECT_LOCATION, p -> {
				p.writeDouble(lat);
				p.writeDouble(lon);
				p.writeFloat(accuracy);
			});
		}

		final class Callback extends HwBinder {
			@Override
			public IHwInterface queryLocalInterface(String descriptor) {
				return null;
			}

			@Override
			public void onTransact(int code, HwParcel req, HwParcel reply, int flags) {
				switch (code) {
				case B_CHAIN: {
					req.enforceInterface(IBASE);
					ArrayList<String> chain = new ArrayList<>();
					chain.add(ICALLBACK);
					chain.add(IBASE);
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.writeStringVector(chain);
					reply.send();
					return;
				}
				case B_DESCRIPTOR:
					req.enforceInterface(IBASE);
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.writeString(ICALLBACK);
					reply.send();
					return;
				case CB_LOCATION: {
					/* types.hal's GnssLocation: flags (uint16) at 0, lat, lon, alt (double) from 8, speed, bearing and the
					 * four accuracies (float) from 32, the time (int64, ms) at 56 */
					req.enforceInterface(ICALLBACK);
					HwBlob b = req.readBuffer(64);
					location(b.getInt16(0) & 0xffff, b.getDouble(8), b.getDouble(16), b.getDouble(24), b.getFloat(32),
					    b.getFloat(36), b.getFloat(40), b.getFloat(44), b.getInt64(56));
					break;
				}
				case CB_SV_STATUS: {
					/* GnssSvStatus: numSvs (uint32) at 0, then 64 GnssSvInfo of 24 bytes from 4, its flags (uint8) at 20 */
					req.enforceInterface(ICALLBACK);
					HwBlob b = req.readBuffer(1540);
					final int n = Math.min(b.getInt32(0), 64);
					int used = 0;
					for (int i = 0; i < n; i++) {
						used += (b.getInt8(4 + 24 * i + 20) & SV_USED_IN_FIX) != 0 ? 1 : 0;
					}
					satellites(used, n);
					break;
				}
				case CB_REQUEST_TIME:
					req.enforceInterface(ICALLBACK);
					requestedTime();
					break;
				default:
					break;
				}
				if ((flags & FLAG_ONEWAY) == 0) {
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.send();
				}
			}
		}
	}

	/* --- AIDL: android.hardware.gnss.IGnss, version 2 on ---------------------------------------------------------- */

	static final class Aidl implements Hal {
		static final String SERVICE = "android.hardware.gnss.IGnss/default";
		static final String IGNSS = "android.hardware.gnss.IGnss";
		static final String ICALLBACK = "android.hardware.gnss.IGnssCallback";
		static final int SET_CALLBACK = 1, START = 14, STOP = 15, INJECT_TIME = 16, INJECT_LOCATION = 17,
		    SET_POSITION_MODE = 20, START_SV_STATUS = 23;
		static final int CB_SV_STATUS = 3, CB_LOCATION = 4, CB_REQUEST_TIME = 9, CB_REQUEST_LOCATION = 10;
		static final int GET_INTERFACE_VERSION = 0x00fffffe, GET_INTERFACE_HASH = 0x00fffffd;
		static final int CALLBACK_VERSION = 2;

		final IBinder gnss;
		int version;
		final Callback callback = new Callback();

		Aidl(IBinder gnss) {
			this.gnss = gnss;
		}

		static Aidl find() {
			try {
				IBinder b = declaredService(SERVICE);
				if (b == null) {
					return null;
				}
				Aidl a = new Aidl(b);
				a.version = a.interfaceVersion();
				return a.version >= 2 ? a : null;
			} catch (Exception e) {
				say("AIDL GNSS HAL: " + e);
				return null;
			}
		}

		interface Args {
			void write(Parcel p);
		}

		/* a call: true where it went and the HAL threw nothing */
		boolean call(int code, Args args) {
			Parcel req = Parcel.obtain(), reply = Parcel.obtain();

			try {
				req.writeInterfaceToken(IGNSS);
				if (args != null) {
					args.write(req);
				}
				gnss.transact(code, req, reply, 0);
				reply.readException();
				return true;
			} catch (Exception e) {
				say("IGnss call " + code + ": " + e);
				return false;
			} finally {
				req.recycle();
				reply.recycle();
			}
		}

		int interfaceVersion() {
			Parcel req = Parcel.obtain(), reply = Parcel.obtain();

			try {
				req.writeInterfaceToken(IGNSS);
				gnss.transact(GET_INTERFACE_VERSION, req, reply, 0);
				reply.readException();
				return reply.readInt();
			} catch (Exception e) {
				say("IGnss's version: " + e);
				return 0;
			} finally {
				req.recycle();
				reply.recycle();
			}
		}

		/* a stable parcelable's frame: its non-null mark and its size, which end() fills in */
		static int begin(Parcel p) {
			p.writeInt(1);
			final int at = p.dataPosition();
			p.writeInt(0);
			return at;
		}

		static void end(Parcel p, int at) {
			final int now = p.dataPosition();
			p.setDataPosition(at);
			p.writeInt(now - at);
			p.setDataPosition(now);
		}

		public String name() {
			return "AIDL version " + version;
		}

		public int version() {
			return 100 + version;
		}

		public boolean setCallback() {
			return call(SET_CALLBACK, p -> p.writeStrongBinder(callback));
		}

		public boolean setPositionMode() {
			/* IGnss.PositionModeOptions */
			return call(SET_POSITION_MODE, p -> {
				final int at = begin(p);
				p.writeInt(0);          /* mode: STANDALONE */
				p.writeInt(0);          /* recurrence: RECURRENCE_PERIODIC */
				p.writeInt(1000);       /* minIntervalMs */
				p.writeInt(0);          /* preferredAccuracyMeters */
				p.writeInt(0);          /* preferredTimeMs */
				p.writeInt(0);          /* lowPowerMode: false */
				end(p, at);
			});
		}

		public boolean start() {
			final boolean started = call(START, null);
			/* (version 3 on: satellites are reported only when asked for) */
			if (started && version >= 3) {
				call(START_SV_STATUS, null);
			}
			return started;
		}

		public boolean stop() {
			return call(STOP, null);
		}

		public void injectTime(long timeMs, long elapsedMs, int uncertaintyMs) {
			call(INJECT_TIME, p -> {
				p.writeLong(timeMs);
				p.writeLong(elapsedMs);
				p.writeInt(uncertaintyMs);
			});
		}

		public void injectLocation(double lat, double lon, float accuracy) {
			/* GnssLocation, with its ElapsedRealtime */
			call(INJECT_LOCATION, p -> {
				final int at = begin(p);
				p.writeInt(LOC_LAT_LONG | LOC_HACC);
				p.writeDouble(lat);
				p.writeDouble(lon);
				p.writeDouble(0);               /* altitude */
				p.writeDouble(0);               /* speed */
				p.writeDouble(0);               /* bearing */
				p.writeDouble(accuracy);        /* horizontal accuracy */
				p.writeDouble(0);               /* vertical accuracy */
				p.writeDouble(0);               /* speed accuracy */
				p.writeDouble(0);               /* bearing accuracy */
				p.writeLong(System.currentTimeMillis());
				final int er = begin(p);
				p.writeInt(1);          /* HAS_TIMESTAMP_NS */
				p.writeLong(SystemClock.elapsedRealtimeNanos());
				p.writeDouble(0);
				end(p, er);
				end(p, at);
			});
		}

		final class Callback extends Binder {
			Callback() {
				/* as a @VintfStability stub marks itself: else the vendor's HAL may not call it */
				try {
					Binder.class.getMethod("markVintfStability").invoke(this);
				} catch (Exception e) {
					say("the callback not marked VINTF-stable: " + e);
				}
				attachInterface(null, ICALLBACK);
			}

			@Override
			protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) {
				try {
					if (code == GET_INTERFACE_VERSION) {
						data.enforceInterface(ICALLBACK);
						reply.writeNoException();
						reply.writeInt(CALLBACK_VERSION);
						return true;
					}
					if (code == GET_INTERFACE_HASH) {
						data.enforceInterface(ICALLBACK);
						reply.writeNoException();
						reply.writeString("");
						return true;
					}
					if (code < FIRST_CALL_TRANSACTION || code > LAST_CALL_TRANSACTION) {
						return super.onTransact(code, data, reply, flags);
					}
					data.enforceInterface(ICALLBACK);
					if (code == CB_LOCATION && data.readInt() != 0) {
						/* GnssLocation: its size, then flags (int), nine doubles, the time (long, ms) */
						data.readInt();
						final int fl = data.readInt();
						final double lat = data.readDouble(), lon = data.readDouble(), alt = data.readDouble();
						final double speed = data.readDouble(), bearing = data.readDouble(), hacc = data.readDouble();
						final double vacc = data.readDouble();
						data.readDouble();
						data.readDouble();
						location(fl, lat, lon, alt, speed, bearing, hacc, vacc, data.readLong());
					} else if (code == CB_SV_STATUS) {
						/* GnssSvInfo[]: its length, then each: its mark, its size, svid, constellation, four floats,
						 * carrierFrequencyHz (long), svFlag -- read by its size, so that more fields would not matter */
						final int n = data.readInt();
						int used = 0;
						for (int i = 0; i < n && n < 1024; i++) {
							if (data.readInt() == 0) {
								continue;
							}
							final int at = data.dataPosition(), size = data.readInt();
							data.setDataPosition(at + 4 + 4 * 6 + 8);
							used += (data.readInt() & SV_USED_IN_FIX) != 0 ? 1 : 0;
							data.setDataPosition(at + size);
						}
						satellites(used, Math.max(n, 0));
					} else if (code == CB_REQUEST_TIME) {
						requestedTime();
					}
					/* (gnssRequestLocationCb, ODCPI: nothing to give it but what locationd gives, when it does) */
				} catch (Exception e) {
					say("IGnssCallback " + code + ": " + e);
				}
				reply.writeNoException();
				return true;
			}
		}
	}

	/* --- the sessions -------------------------------------------------------------------------------------------- */

	static synchronized void startSession() {
		stopAt = 0;
		if (running) {
			return;
		}
		final boolean mode = hal.setPositionMode(), started = hal.start();
		running = started;
		say("a session: position mode " + (mode ? "set" : "refused") + ", " + (started ? "started" : "not started"));
	}

	/* a stop asked for a minute ago or more, made: under the lock, as a session asked for just now takes the stop back */
	static synchronized void lingered() {
		if (stopAt != 0 && SystemClock.elapsedRealtime() >= stopAt) {
			stopAt = 0;
			stopSession();
		}
	}

	static synchronized void stopSession() {
		if (!running) {
			return;
		}
		hal.stop();
		running = false;
		say("the session stopped (" + fixes + " fixes)");
	}

	/*
	 * darwin-launcher's socket, fd 3, kept for as long as this runs: a ParcelFileDescriptor no longer referenced
	 * closes its descriptor when the collector finalizes it, and the next write to the kernel failed (EBADF:
	 * darwin-sensord ended so, minutes into a run, once the events it passed on had the collector running)
	 */
	static ParcelFileDescriptor channel;

	public static void main(String[] argv) throws Exception {
		testing = argv.length > 0 && argv[0].equals("-t");
		final int seconds = testing && argv.length > 1 ? Integer.parseInt(argv[1]) : 60;
		FileInputStream in = null;

		if (!testing) {
			channel = ParcelFileDescriptor.adoptFd(3);
			FileDescriptor fd = channel.getFileDescriptor();
			in = new FileInputStream(fd);
			out = new FileOutputStream(fd);
		}
		/* (threads for the callbacks: hwbinder's for HIDL, binder's for AIDL -- app_process starts the latter) */
		HwBinder.configureRpcThreadpool(2, true);
		Thread pool = new Thread(HwBinder::joinRpcThreadpool, "hwbinder");
		pool.setDaemon(true);
		pool.start();

		hal = Hidl.find();
		if (hal == null) {
			hal = Aidl.find();
		}
		final boolean set = hal != null && hal.setCallback();
		say(hal == null ? "no GNSS HAL (neither HIDL nor AIDL version 2 on): no receiver"
		    : "the GNSS HAL, " + hal.name() + ": its callback " + (set ? "set" : "refused"));
		send(GSI_GNSS_HELLO, set ? hal.version() : 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
		if (!set) {
			if (testing) {
				System.exit(1);
			}
			/* (nothing to give the kernel: kept until darwin-launcher goes, so that it does not see an end it would report) */
			while (in.read(new byte[MSG]) > 0) {
			}
			return;
		}
		hal.injectTime(System.currentTimeMillis(), SystemClock.elapsedRealtime(), 1000);

		if (testing) {
			startSession();
			Thread.sleep(seconds * 1000L);
			stopSession();
			say(fixes + " fixes in " + seconds + " s");
			System.exit(fixes > 0 ? 0 : 1);
		}

		/* the linger: a stop asked for is made a minute later, unless a session is asked for again meanwhile */
		Thread linger = new Thread(() -> {
			for (;;) {
				SystemClock.sleep(1000);
				lingered();
			}
		}, "linger");
		linger.setDaemon(true);
		linger.start();

		final byte[] buf = new byte[MSG];
		for (;;) {
			final int n = in.read(buf);
			if (n <= 0) {
				break;
			}
			if (n != MSG) {
				continue;
			}
			ByteBuffer b = ByteBuffer.wrap(buf).order(ByteOrder.LITTLE_ENDIAN);
			if (b.getInt(0) != GSI_GNSS_MAGIC) {
				continue;
			}
			final int op = b.getInt(4);
			if (op == GSI_GNSS_RUN && b.getInt(8) != 0) {
				startSession();
			} else if (op == GSI_GNSS_RUN) {
				stopAt = SystemClock.elapsedRealtime() + LINGER_MS;
			} else if (op == GSI_GNSS_HINT) {
				hal.injectLocation(Double.longBitsToDouble(b.getLong(16)), Double.longBitsToDouble(b.getLong(24)),
				    Float.intBitsToFloat(b.getInt(36)));
			}
		}
		stopSession();
		say("darwin-launcher is gone: the end");
		System.exit(0);
	}
}
