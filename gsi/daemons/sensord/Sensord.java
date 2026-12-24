/*
 * darwin-sensord: the sensors of the phone Darwin runs on as a process of Linux (gsi), through Android's Sensors HAL
 * (osfmk/gsi/gsi_sensors.h): the accelerometer, the gyroscope, the magnetometer, the ambient light, the proximity, the
 * step counter and the pick-up gesture, as Darwin's side has them from a phone's own sensor hub (sys/board/motion.h).
 *
 * Android's own sensor service is system_server's, which the GSI does not run; this does what its SensorService does
 * with the HAL, whichever the vendor has, tried in this order:
 *
 *   AIDL      android.hardware.sensors.ISensors/default (Android 13's vendors on): calls by transaction number in
 *             ISensors.aidl's order (activate 1, batch 2, getSensorsList 5, initialize 6), stable AIDL's parcelables.
 *   HIDL 2.x  android.hardware.sensors@2.0::ISensors (2.1's serve it too: Android 10 to 12): getSensorsList 1,
 *             activate 3, initialize 4, batch 5, its parcels through the framework's hidden android.os.HwParcel and
 *             HwBlob (../gnssd/stubs/ declares them for the compiler alone).
 *   HIDL 1.0  android.hardware.sensors@1.0::ISensors (Android 8 and 9): the same, but poll 4 instead of initialize --
 *             a call that waits for the HAL's next events, made over and over by a thread of its own.
 *
 * AIDL's and HIDL 2.x's events do not come by calls: the client makes a fast message queue (libfmq's FMQ, synchronized,
 * with an event flag word) in shared memory and hands the HAL its descriptor -- its grantors (read pointer, write
 * pointer, the data, the flag word) and the memory's descriptor; AIDL's an android.hardware.common.fmq.MQDescriptor,
 * HIDL's a struct with the grantors' vector and a native handle -- and the HAL writes the events there. An event is
 * the time (8 bytes), the sensor's handle and type (4 each), then its payload: AIDL's union as the NDK lays it out
 * (its tag, then 8-aligned its value: from 24, 96 bytes in all), HIDL's from 16 (80 in all). The HAL refuses a queue
 * whose element is of another size. The pointers count bytes; this reads what was written every 10 ms while a sensor
 * that streams at a rate is on, every 250 ms otherwise, and moves the read pointer on (no futex from Java: the HAL
 * waits on the flag word only when the queue is full, which reading at that pace keeps it from being). A queue for the
 * wake locks, which the HAL reads, is made too.
 *
 * Which sensor of each kind: the first that does not wake the phone (the pick-up gesture's only ones do). Darwin says
 * which it wants (GSI_SENSOR_WANT, kern.darwin.sensors_wanted); the light is on always (the automatic brightness). The
 * accelerometer, gyroscope and magnetometer at 50 a second; the others when they change; the pick-up gesture, which
 * fires once, on again after it fires while it is wanted.
 *
 * The flashlight is here too, as Android's is the camera server's: ICameraService.setTorchMode, through the framework's
 * own android.hardware.ICameraService (whose methods are this Android's: their arguments are filled by their types --
 * the camera, on or off, a token of ours, an AttributionSourceState of this process, 0), on the first camera that
 * takes it -- the first camera whose characteristics say it has a flash (ICameraService.getCameraCharacteristics,
 * filled the same way; the target SDK its first number), else the first that takes it. At a level where the camera
 * has levels (FLASH_TORCH_STRENGTH_MAX_LEVEL, Android 15's, or FLASH_INFO_STRENGTH_MAXIMUM_LEVEL, 13's, above 1:
 * turnOnTorchWithStrengthLevel, Darwin's 0 to 1000 to the camera's 1 to its maximum). Where it has none -- a HIDL
 * camera provider has none to give, whatever the LED can -- the level is set on the LED Linux has the camera's torch as
 * (/sys/class/leds/<...torch...>, Qualcomm's led:torch_N): the camera server switches the torch on, and each torch LED
 * it lit is then set to the level as a share of the current it lit it at, Android's own -- never more, as a phone of
 * Darwin's own keeps it (bsd/dev/board/torch.c) -- at least 1; Qualcomm's driver takes a new current at once. Else on
 * or off.
 *
 * It serves the vendor's processes what system_server's SensorService does too -- Android's sensor manager,
 * ISensorManager@1.0, which they wait for without it (below) -- and the sensors they turn on are on beside Darwin's. A
 * HAL that dies is connected again.
 *
 *   darwin-sensord           (darwin-launcher's: its end of their socket on fd 3)
 *   darwin-sensord -t [SECONDS]   (by hand, as root, Android's framework stopped: the sensors listed, each one read)
 */
package darwin;

import android.os.Binder;
import android.os.HwBinder;
import android.os.HwBlob;
import android.os.HwParcel;
import android.os.IBinder;
import android.os.IHwBinder;
import android.os.IHwInterface;
import android.os.NativeHandle;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.SharedMemory;
import android.os.SystemClock;

import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.concurrent.ConcurrentHashMap;

public final class Sensord {
	/* osfmk/gsi/gsi_sensors.h */
	static final int GSI_SENSOR_MAGIC = 0x32535347, GSI_SENSOR_HELLO = 1, GSI_SENSOR_FOUND = 2, GSI_SENSOR_SAMPLE = 3, GSI_SENSOR_STREAMS = 4, GSI_SENSOR_WANT = 5,
	    GSI_SENSOR_TORCH = 6;
	static final int HAS_TORCH = 1 << 7;
	static final int MSG = 32;
	static final int HAL_NONE = 0, HAL_AIDL = 1, HAL_HIDL2 = 2, HAL_HIDL1 = 3;

	/* sys/board/motion.h's DARWIN_MOTION_*, and the Android sensor type each is */
	static final int ACCEL = 0, GYRO = 1, MAG = 2, LIGHT = 3, PROXIMITY = 4, STEPS = 5, PICKUP = 6, KINDS = 7;
	static final int[] ANDROID_TYPE = { 1, 4, 2, 5, 8, 19, 25 };
	static final String[] NAME = { "accelerometer", "gyroscope", "magnetometer", "light", "proximity", "steps", "pick-up" };
	static final boolean[] AT_A_RATE = { true, true, true, false, false, false, false };
	static final long RATE_NS = 20_000_000L;       /* 50 a second */
	static final float RATE_HZ = 50f;
	static final int FLAG_WAKE_UP = 1;
	/* SensorInfo's flags: the reporting mode (continuous 0, on change 2, one shot 4, special 6) */
	static final int REPORTING_MODE = 0xe, CONTINUOUS = 0, ONE_SHOT = 4;

	static final int EVENTS = 1024, WAKE_LOCKS = 64;

	static final class Sensor {
		int handle = -1, flags;
		float maxRange;
		String name = "";
	}

	/* a sensor of the HAL's list, all of it: SensorInfo, whose fields AIDL's and HIDL's have in the same order */
	static final class Info {
		int handle, version, type, minDelay, fifoReserved, fifoMax, maxDelay, flags;
		String name = "", vendor = "", typeAsString = "", permission = "";
		float maxRange, resolution, power;

		boolean wakes() {
			return (flags & FLAG_WAKE_UP) != 0;
		}

		int reporting() {
			return flags & REPORTING_MODE;
		}
	}

	static final ArrayList<Info> infos = new ArrayList<>();
	static final HashMap<Integer, Info> byHandle = new HashMap<>();

	static void listed(Info s, StringBuilder all) {
		infos.add(s);
		byHandle.put(s.handle, s);
		listed(s.handle, s.type, s.flags, s.maxRange, s.name, all);
	}

	/* a sensor of the HAL's list */
	static void listed(int handle, int type, int flags, float maxRange, String name, StringBuilder all) {
		if (all != null) {
			all.append(String.format("\n  %#x type %d%s %s", handle, type, (flags & FLAG_WAKE_UP) != 0 ? " (wakes)" : "",
			    name));
		}
		for (int k = 0; k < KINDS; k++) {
			if (type != ANDROID_TYPE[k]) {
				continue;
			}
			Sensor s = sensor[k];
			final boolean wakes = (flags & FLAG_WAKE_UP) != 0;
			if (s.handle < 0 || (!wakes && (s.flags & FLAG_WAKE_UP) != 0)) {
				s.handle = handle;
				s.flags = flags;
				s.maxRange = maxRange;
				s.name = name != null ? name : "";
			}
		}
	}

	/* the HAL, whichever */
	interface Hal {
		int kind();
		String name();
		boolean list(StringBuilder all);
		boolean begin();                        /* its queues or its poll: events from now */
		boolean activate(int handle, boolean on);
		boolean batch(int handle, long periodNs, long latencyNs);
		boolean dead();                         /* a call found its process gone */
		void watch(Runnable gone);              /* `gone' run when its process goes */
	}

	static final Sensor[] sensor = new Sensor[KINDS];
	static Hal hal;
	static FileOutputStream out;
	static boolean testing;
	static int active, wanted = 1 << LIGHT;
	static final long[] samples = new long[KINDS];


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
		System.err.println("darwin-sensord: " + s);
	}

	/* --- to the kernel ----------------------------------------------------------------------------------------- */

	static final Object sending = new Object();

	static void send(int op, int a0, int a1, int v0, int v1, int v2, int accuracy) {
		if (testing || out == null) {
			return;
		}
		ByteBuffer b = ByteBuffer.allocate(MSG).order(ByteOrder.LITTLE_ENDIAN);
		b.putInt(GSI_SENSOR_MAGIC).putInt(op).putInt(a0).putInt(a1).putInt(v0).putInt(v1).putInt(v2).putInt(accuracy);
		synchronized (sending) {
			try {
				out.write(b.array());
			} catch (IOException e) {
				say("darwin-launcher is gone: " + e.getMessage());
				System.exit(0);
			}
		}
	}

	/* an event's fields, wherever it lies: the queue's memory or a HIDL poll's buffer */
	interface Event {
		int i32(int at);
		long i64(int at);
		float f32(int at);
		byte i8(int at);
	}

	static final long[] lastSample = new long[KINDS];

	/* one event: the sensor's handle at 8, the payload at `payload' */
	static void event(Event e, int payload) {
		final int handle = e.i32(8);
		for (Client c : posting) {
			if (c.on.containsKey(handle)) {
				c.post(e, payload, handle);
			}
		}
		int k = -1;
		for (int i = 0; i < KINDS; i++) {
			if (sensor[i].handle == handle && sensor[i].handle >= 0) {
				k = i;
				break;
			}
		}
		if (k < 0 || (active & 1 << k) == 0) {
			return;
		}
		if (AT_A_RATE[k]) {
			/* (at Darwin's rate, where a HAL's queue has the sensor on faster) */
			final long t = e.i64(0);
			if (t > lastSample[k] && t - lastSample[k] < RATE_NS * 9 / 10) {
				return;
			}
			lastSample[k] = t;
		}
		int v0, v1 = 0, v2 = 0, accuracy = -1;
		switch (k) {
		case ACCEL:
		case GYRO:
		case MAG:
			v0 = Float.floatToRawIntBits(e.f32(payload));
			v1 = Float.floatToRawIntBits(e.f32(payload + 4));
			v2 = Float.floatToRawIntBits(e.f32(payload + 8));
			accuracy = e.i8(payload + 12);
			break;
		case PROXIMITY: {
			final float cm = e.f32(payload);
			v0 = cm < sensor[PROXIMITY].maxRange && cm < 5f ? 1 : 0;
			v1 = (int)Math.max(0f, cm);
			break;
		}
		case STEPS:
			v0 = Float.floatToRawIntBits((float)e.i64(payload));
			break;
		case PICKUP:
			v0 = Float.floatToRawIntBits(1f);
			break;
		default:
			v0 = Float.floatToRawIntBits(e.f32(payload));
			break;
		}
		if (samples[k]++ == 0 || testing && samples[k] <= 2) {
			say("the " + NAME[k] + ": " + (k == PROXIMITY ? (v0 != 0 ? "near" : "far") + " (" + v1 + " cm)"
			    : k == STEPS ? (long)Float.intBitsToFloat(v0) + " steps"
			    : String.format("%.3f %.3f %.3f", Float.intBitsToFloat(v0), Float.intBitsToFloat(v1), Float.intBitsToFloat(v2))));
		}
		send(GSI_SENSOR_SAMPLE, k, 0, v0, v1, v2, accuracy);
		if (k == PICKUP) {
			/* (it fires once: on again while it is wanted) */
			new Thread(() -> {
				synchronized (Sensord.class) {
					if ((wanted & 1 << PICKUP) != 0) {
						hal.activate(sensor[PICKUP].handle, true);
					}
				}
			}).start();
		}
	}

	/* --- the wish: which sensors are on ---------------------------------------------------------------------- */

	/*
	 * Darwin's wish and the HALs' (their queues of Android's sensor manager, below) together: a sensor is on while
	 * either wants it, at the shortest period and the shortest batching latency asked for. halOn: the sensors on, each
	 * with the period and the latency it was given (ns).
	 */
	static final HashMap<Integer, long[]> halOn = new HashMap<>();
	static volatile boolean fast;           /* a continuous sensor on: its events read every 10 ms, else every 250 */

	static synchronized boolean apply(int handle) {
		boolean want = false;
		long period = Long.MAX_VALUE, latency = Long.MAX_VALUE;
		for (int k = 0; k < KINDS; k++) {
			if (sensor[k].handle == handle && (wanted & 1 << k) != 0) {
				want = true;
				period = Math.min(period, AT_A_RATE[k] ? RATE_NS : 200_000_000L);
				latency = 0;
			}
		}
		for (Client c : clients) {
			final long[] w = c.on.get(handle);
			if (w != null) {
				want = true;
				period = Math.min(period, w[0]);
				latency = Math.min(latency, w[1]);
			}
		}
		final long[] now = halOn.get(handle);
		if (!want && now != null) {
			hal.activate(handle, false);
			halOn.remove(handle);
		} else if (want && (now == null || now[0] != period || now[1] != latency)) {
			hal.batch(handle, period, latency);
			if (now != null || hal.activate(handle, true)) {
				halOn.put(handle, new long[] { period, latency });
			}
		}
		boolean continuous = false;
		for (int h : halOn.keySet()) {
			final Info s = byHandle.get(h);
			continuous |= s != null && s.reporting() == CONTINUOUS;
		}
		fast = continuous;
		return halOn.containsKey(handle);
	}

	/*
	 * The Sensors HAL found and given its queues. Xiaomi's multihal (redwood's) dies as it is initialized a second time
	 * (SIGSEGV in HalProxy::initializeCommon) -- by the darwin-sensord of darwin-launcher started again, the first one's queues gone:
	 * 37 of the 50 tombstones the phone kept from two days of tests, each a run without sensors -- and init starts it
	 * again at once; the new one is then given them. A HAL that goes while this runs is connected again (reconnect).
	 */
	static boolean connect(StringBuilder all) {
		for (int tries = 0; ; tries++) {
			Hal h = Aidl.find();
			if (h == null) {
				h = Hidl.find();
			}
			if (h == null) {
				return false;
			}
			hal = h;
			if (infos.isEmpty() && !h.list(all)) {
				return false;
			}
			if (h.begin()) {
				h.watch(Sensord::reconnect);
				return true;
			}
			if (!h.dead() || tries == 4) {
				return false;
			}
			say("the Sensors HAL died as it was given its queues: given them again once init has started it again");
			SystemClock.sleep(1000);
		}
	}

	/* the HAL gone: connected again, and the sensors that were on on again */
	static void reconnect() {
		new Thread(() -> {
			synchronized (Sensord.class) {
				final ArrayList<Integer> were = new ArrayList<>(halOn.keySet());
				halOn.clear();
				say("the Sensors HAL died: connecting again");
				if (!connect(null)) {
					say("the Sensors HAL is not back: no sensors");
					return;
				}
				for (int h : were) {
					apply(h);
				}
				say("the Sensors HAL is back: " + halOn.size() + " of the " + were.size() + " sensors on again");
			}
		}, "reconnect").start();
	}

	static synchronized void follow(int want) {
		wanted = want | (testing ? (1 << KINDS) - 1 : 0);      /* (the light too while the display is lit: the kernel's word) */
		for (int k = 0; k < KINDS; k++) {
			if (sensor[k].handle >= 0) {
				final boolean on = apply(sensor[k].handle) && (wanted & 1 << k) != 0;
				active = on ? active | 1 << k : active & ~(1 << k);
			}
		}
		send(GSI_SENSOR_STREAMS, active, 0, 0, 0, 0, 0);
	}

	/* --- Android's sensor manager, for Android's own HALs ---------------------------------------------------------- */

	/*
	 * android.frameworks.sensorservice@1.0::ISensorManager/default (frameworks/hardware/interfaces/sensorservice/1.0):
	 * what system_server's SensorService serves to the vendor's processes on Android -- on redwood its policy lets the
	 * display composer, the camera provider, the location daemons and a ROM's own look for it. The GSI runs no
	 * system_server: unserved, a process that looks for it waits, libhidl asking hwservicemanager again every second for
	 * as long as the phone runs, and hwservicemanager asks init each time to start it (ctl.interface_start: init's
	 * "Could not find ... ISensorManager/default" in the kernel's log). Here it is the HAL's sensors, as SensorService
	 * has them: the list, the default sensor of a type (the first that does not wake the phone, or that does for the
	 * types Android's SensorManager takes the waking one of), and event queues -- a sensor a queue enables is on as
	 * Darwin's are (apply, above), and each of its events goes to the queue's callback (IEventQueueCallback.onEvent, one
	 * way). No direct report channels: UNKNOWN_ERROR, ISensorManager.hal's answer for a channel not made.
	 */
	static final String IBASE = "android.hidl.base@1.0::IBase";
	static final String ISENSOR_MANAGER = "android.frameworks.sensorservice@1.0::ISensorManager";
	static final String IEVENT_QUEUE = "android.frameworks.sensorservice@1.0::IEventQueue";
	static final String IEVENT_QUEUE_CALLBACK = "android.frameworks.sensorservice@1.0::IEventQueueCallback";
	/* its methods in ISensorManager.hal's order, IEventQueue's, IEventQueueCallback's; IBase's (B_PACK_CHARS(0x0f, ...)) */
	static final int GET_SENSOR_LIST = 1, GET_DEFAULT_SENSOR = 2, CREATE_ASHMEM_CHANNEL = 3, CREATE_GRALLOC_CHANNEL = 4,
	    CREATE_EVENT_QUEUE = 5;
	static final int ENABLE_SENSOR = 1, DISABLE_SENSOR = 2, ON_EVENT = 1;
	static final int B_CHAIN = 0x0f43484e, B_DESCRIPTOR = 0x0f445343, B_HASH_CHAIN = 0x0f485348, B_PING = 0x0f504e47,
	    B_DEBUG_INFO = 0x0f524546;
	static final int FLAG_ONEWAY = 1;
	/* Result */
	static final int OK = 0, NOT_EXIST = 1, BAD_VALUE = 5, INVALID_OPERATION = 6, UNKNOWN_ERROR = 7;
	/* the types whose default sensor is the one that wakes the phone (Android's SensorManager::getDefaultSensor) */
	static final int[] WAKING_DEFAULT = { 8, 17, 22, 23, 24, 25, 26, 34, 36 };
	static final int HIDL_EVENT_BYTES = 80, HIDL_PAYLOAD = 16, PAYLOAD_BYTES = 64;

	static final ArrayList<Client> clients = new ArrayList<>();
	static volatile Client[] posting = new Client[0];
	static final java.util.HashSet<Integer> told = new java.util.HashSet<>();
	static Manager manager;

	/* a HIDL object of ours: IBase's calls answered, the rest by the interface */
	abstract static class Served extends HwBinder {
		final String descriptor;

		Served(String descriptor) {
			this.descriptor = descriptor;
		}

		@Override
		public IHwInterface queryLocalInterface(String d) {
			return null;
		}

		/* true where it answered */
		abstract boolean call(int code, HwParcel req, HwParcel reply);

		@Override
		public void onTransact(int code, HwParcel req, HwParcel reply, int flags) {
			try {
				switch (code) {
				case B_CHAIN: {
					req.enforceInterface(IBASE);
					ArrayList<String> chain = new ArrayList<>();
					chain.add(descriptor);
					chain.add(IBASE);
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.writeStringVector(chain);
					reply.send();
					return;
				}
				case B_DESCRIPTOR:
					req.enforceInterface(IBASE);
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.writeString(descriptor);
					reply.send();
					return;
				case B_HASH_CHAIN: {
					/* vec<uint8_t[32]>: zeros, as an interface not frozen answers (lshal's alone to look) */
					req.enforceInterface(IBASE);
					HwBlob vec = new HwBlob(16), hashes = new HwBlob(64);
					for (int i = 0; i < 64; i += 8) {
						hashes.putInt64(i, 0);
					}
					vec.putBlob(0, hashes);
					vec.putInt32(8, 2);
					vec.putBool(12, false);
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.writeBuffer(vec);
					reply.send();
					return;
				}
				case B_DEBUG_INFO: {
					/* DebugInfo: pid, ptr, arch (IS_64BIT) */
					req.enforceInterface(IBASE);
					HwBlob info = new HwBlob(24);
					info.putInt32(0, android.os.Process.myPid());
					info.putInt32(4, 0);
					info.putInt64(8, 0);
					info.putInt32(16, 1);
					info.putInt32(20, 0);
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.writeBuffer(info);
					reply.send();
					return;
				}
				default:
					if (code < 0x0f000000 && call(code, req, reply)) {
						return;
					}
				}
			} catch (Exception e) {
				say(descriptor + " call " + code + ": " + e);
			}
			if ((flags & FLAG_ONEWAY) == 0) {
				/* (IBase's ping and the rest: done) */
				reply.writeStatus(HwParcel.STATUS_SUCCESS);
				reply.send();
			}
		}
	}

	/* SensorInfo@1.0 at `at': its strings embedded */
	static void put(HwBlob b, int at, Info s) {
		b.putInt32(at, s.handle);
		b.putString(at + 8, s.name);
		b.putString(at + 24, s.vendor);
		b.putInt32(at + 40, s.version);
		b.putInt32(at + 44, s.type);
		b.putString(at + 48, s.typeAsString);
		b.putFloat(at + 64, s.maxRange);
		b.putFloat(at + 68, s.resolution);
		b.putFloat(at + 72, s.power);
		b.putInt32(at + 76, s.minDelay);
		b.putInt32(at + 80, s.fifoReserved);
		b.putInt32(at + 84, s.fifoMax);
		b.putString(at + 88, s.permission);
		b.putInt32(at + 104, s.maxDelay);
		b.putInt32(at + 108, s.flags);
	}

	static Info defaultSensor(int type) {
		boolean wakes = false;
		for (int t : WAKING_DEFAULT) {
			wakes |= t == type;
		}
		for (Info s : infos) {
			if (s.type == type && s.wakes() == wakes) {
				return s;
			}
		}
		return null;
	}

	static final class Manager extends Served {
		Manager() {
			super(ISENSOR_MANAGER);
		}

		@Override
		boolean call(int code, HwParcel req, HwParcel reply) {
			req.enforceInterface(ISENSOR_MANAGER);
			switch (code) {
			case GET_SENSOR_LIST: {
				final int n = infos.size();
				HwBlob vec = new HwBlob(16), list = new HwBlob(n * Hidl.SENSOR_INFO_BYTES);
				for (int i = 0; i < n; i++) {
					put(list, i * Hidl.SENSOR_INFO_BYTES, infos.get(i));
				}
				vec.putBlob(0, list);
				vec.putInt32(8, n);
				vec.putBool(12, false);
				reply.writeStatus(HwParcel.STATUS_SUCCESS);
				reply.writeBuffer(vec);
				reply.writeInt32(OK);
				break;
			}
			case GET_DEFAULT_SENSOR: {
				final Info s = defaultSensor(req.readInt32());
				HwBlob info = new HwBlob(Hidl.SENSOR_INFO_BYTES);
				put(info, 0, s != null ? s : new Info());
				reply.writeStatus(HwParcel.STATUS_SUCCESS);
				reply.writeBuffer(info);
				reply.writeInt32(s != null ? OK : NOT_EXIST);
				break;
			}
			case CREATE_ASHMEM_CHANNEL:
			case CREATE_GRALLOC_CHANNEL:
				reply.writeStatus(HwParcel.STATUS_SUCCESS);
				reply.writeStrongBinder(null);
				reply.writeInt32(UNKNOWN_ERROR);
				break;
			case CREATE_EVENT_QUEUE: {
				final IHwBinder callback = req.readStrongBinder();
				final Client c = callback != null ? new Client(callback) : null;
				if (c != null) {
					synchronized (Sensord.class) {
						clients.add(c);
						posting = clients.toArray(new Client[0]);
					}
				}
				reply.writeStatus(HwParcel.STATUS_SUCCESS);
				reply.writeStrongBinder(c);
				reply.writeInt32(c != null ? OK : BAD_VALUE);
				break;
			}
			default:
				return false;
			}
			reply.send();
			return true;
		}
	}

	/* an event queue: the sensors it has on (period and latency, ns), its callback */
	static final class Client extends Served {
		final IHwBinder callback;
		final ConcurrentHashMap<Integer, long[]> on = new ConcurrentHashMap<>();

		Client(IHwBinder callback) {
			super(IEVENT_QUEUE);
			this.callback = callback;
			try {
				callback.linkToDeath(cookie -> gone(), 0);
			} catch (Exception e) {
				/* (its end found when a call to it fails) */
			}
		}

		@Override
		boolean call(int code, HwParcel req, HwParcel reply) {
			req.enforceInterface(IEVENT_QUEUE);
			final int handle = req.readInt32(), result;
			if (code == ENABLE_SENSOR) {
				final int periodUs = req.readInt32();
				result = enable(handle, periodUs, req.readInt64());
			} else if (code == DISABLE_SENSOR) {
				synchronized (Sensord.class) {
					result = on.remove(handle) != null ? OK : BAD_VALUE;
					apply(handle);
				}
			} else {
				return false;
			}
			reply.writeStatus(HwParcel.STATUS_SUCCESS);
			reply.writeInt32(result);
			reply.send();
			return true;
		}

		/* as SensorService takes it: the period within the sensor's own, a one-shot sensor not batched */
		int enable(int handle, int periodUs, long latencyUs) {
			final Info s = byHandle.get(handle);
			if (s == null || hal == null) {
				return BAD_VALUE;
			}
			long us = Math.max(periodUs, s.minDelay > 0 ? s.minDelay : 0);
			if (s.maxDelay > 0) {
				us = Math.min(us, s.maxDelay);
			}
			final long[] w = { us * 1000, s.reporting() == ONE_SHOT ? 0 : Math.max(latencyUs, 0) * 1000 };
			synchronized (Sensord.class) {
				on.put(handle, w);
				if (!apply(handle)) {
					on.remove(handle);
					apply(handle);
					return INVALID_OPERATION;
				}
				if (told.add(handle)) {
					say("Android's sensor manager: " + s.name + " (type " + s.type + ", flags 0x" + Integer.toHexString(s.flags)
					    + ") on for a HAL, every " + us + " us, batched " + w[1] / 1000 + " us");
				}
			}
			return OK;
		}

		/* one event, as IEventQueueCallback.onEvent has it: Event@1.0 (the HAL's AIDL payload is the same from 24) */
		void post(Event e, int payload, int handle) {
			HwBlob b = new HwBlob(HIDL_EVENT_BYTES);
			b.putInt64(0, e.i64(0));
			b.putInt32(8, handle);
			b.putInt32(12, e.i32(12));
			for (int i = 0; i < PAYLOAD_BYTES; i += 4) {
				b.putInt32(HIDL_PAYLOAD + i, e.i32(payload + i));
			}
			HwParcel req = new HwParcel(), rep = new HwParcel();
			req.writeInterfaceToken(IEVENT_QUEUE_CALLBACK);
			req.writeBuffer(b);
			try {
				callback.transact(ON_EVENT, req, rep, FLAG_ONEWAY);
				req.releaseTemporaryStorage();
			} catch (Exception x) {
				new Thread(this::gone).start();
				return;
			} finally {
				rep.release();
			}
			final Info s = byHandle.get(handle);
			if (s != null && s.reporting() == ONE_SHOT && on.remove(handle) != null) {
				new Thread(() -> apply(handle)).start();
			}
		}

		/* the queue's process gone: its sensors off where nothing else wants them */
		void gone() {
			synchronized (Sensord.class) {
				if (!clients.remove(this)) {
					return;
				}
				posting = clients.toArray(new Client[0]);
				final ArrayList<Integer> handles = new ArrayList<>(on.keySet());
				on.clear();
				for (int h : handles) {
					apply(h);
				}
			}
		}
	}

	/* --- a fast message queue (AIDL's and HIDL 2.x's) -------------------------------------------------------- */

	static final class Queue {
		final int quantum, dataBytes, flagAt;
		final SharedMemory memory;
		final ByteBuffer map;
		final FileDescriptor raw;
		long read;

		/* `count' elements of `quantum' bytes: the read pointer at 0, the write pointer at 8, the data from 16, the
		 * event flag word after it, 8-aligned */
		Queue(String name, int quantum, int count) throws Exception {
			this.quantum = quantum;
			dataBytes = quantum * count;
			flagAt = (16 + dataBytes + 7) & ~7;
			memory = SharedMemory.create(name, flagAt + 8);
			map = memory.mapReadWrite().order(ByteOrder.LITTLE_ENDIAN);
			for (int i = 0; i < flagAt + 8; i += 4) {
				map.putInt(i, 0);
			}
			raw = (FileDescriptor)SharedMemory.class.getMethod("getFileDescriptor").invoke(memory);
		}

		int[][] grantors() {
			return new int[][] { { 0, 8 }, { 8, 8 }, { 16, dataBytes }, { flagAt, 4 } };
		}

		/*
		 * What was written since the last look, each event handed over; the read pointer moved on. The HAL holds a wake
		 * lock for each event of a sensor that wakes the phone until it is told the event was handled: the count of them
		 * into `handled', the wake locks' queue (which the HAL looks at again at least every half second or so as it waits
		 * on it: no futex to wake it from here).
		 */
		void drain(int payload, Queue handled) {
			final long written = map.getLong(8);
			if (written - read > dataBytes) {
				read = written - dataBytes;     /* (behind by a whole queue: the oldest are gone) */
			}
			int wakes = 0;
			for (; read + quantum <= written; read += quantum) {
				final int at = 16 + (int)(read % dataBytes);
				final Info s = byHandle.get(map.getInt(at + 8));
				wakes += s != null && s.wakes() ? 1 : 0;
				event(new Event() {
					public int i32(int o) { return map.getInt(at + o); }
					public long i64(int o) { return map.getLong(at + o); }
					public float f32(int o) { return map.getFloat(at + o); }
					public byte i8(int o) { return map.get(at + o); }
				}, payload);
			}
			map.putLong(0, read);
			if (wakes != 0 && handled != null) {
				handled.put(wakes);
			}
		}

		/* one element of 4 bytes written, where there is room */
		void put(int value) {
			final long written = map.getLong(8);
			if (written + quantum - map.getLong(0) > dataBytes) {
				return;
			}
			map.putInt(16 + (int)(written % dataBytes), value);
			map.putLong(8, written + quantum);
		}
	}

	/* --- AIDL ------------------------------------------------------------------------------------------------- */

	static final class Aidl implements Hal {
		static final String SERVICE = "android.hardware.sensors.ISensors/default";
		static final String ISENSORS = "android.hardware.sensors.ISensors";
		static final String ICALLBACK = "android.hardware.sensors.ISensorsCallback";
		static final int ACTIVATE = 1, BATCH = 2, GET_SENSORS_LIST = 5, INITIALIZE = 6;
		static final int GET_INTERFACE_VERSION = 0x00fffffe, GET_INTERFACE_HASH = 0x00fffffd;
		static final int EVENT_BYTES = 96, PAYLOAD = 24;

		final IBinder binder;
		Queue events, wakeLocks;
		volatile boolean dead;

		Aidl(IBinder binder) {
			this.binder = binder;
		}

		static Aidl find() {
			try {
				IBinder b = declaredService(SERVICE);
				return b != null ? new Aidl(b) : null;
			} catch (Exception e) {
				return null;
			}
		}

		interface Args {
			void write(Parcel p);
		}

		interface Reply {
			void read(Parcel p);
		}

		boolean call(int code, Args args, Reply reply) {
			Parcel req = Parcel.obtain(), rep = Parcel.obtain();

			try {
				req.writeInterfaceToken(ISENSORS);
				if (args != null) {
					args.write(req);
				}
				binder.transact(code, req, rep, 0);
				rep.readException();
				if (reply != null) {
					reply.read(rep);
				}
				return true;
			} catch (Exception e) {
				say("ISensors call " + code + ": " + e);
				dead |= e instanceof android.os.DeadObjectException;
				return false;
			} finally {
				req.recycle();
				rep.recycle();
			}
		}

		static String text(String s) {
			return s != null ? s : "";
		}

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

		/* MQDescriptor<T, SynchronizedReadWrite> */
		static void descriptor(Parcel p, Queue q) throws IOException {
			final int at = begin(p);
			final int[][] grantors = q.grantors();
			p.writeInt(grantors.length);
			for (int[] g : grantors) {
				final int ga = begin(p);
				p.writeInt(0);          /* fdIndex */
				p.writeInt(g[0]);       /* offset */
				p.writeLong(g[1]);      /* extent */
				end(p, ga);
			}
			final int ha = begin(p);        /* NativeHandle: fds (ParcelFileDescriptor[]), ints */
			p.writeInt(1);
			p.writeInt(1);
			ParcelFileDescriptor.dup(q.raw).writeToParcel(p, 0);
			p.writeInt(0);
			end(p, ha);
			p.writeInt(q.quantum);
			p.writeInt(1);                  /* SynchronizedReadWrite */
			end(p, at);
		}

		public int kind() {
			return HAL_AIDL;
		}

		public boolean dead() {
			return dead;
		}

		public void watch(Runnable gone) {
			try {
				binder.linkToDeath(gone::run, 0);
			} catch (Exception e) {
				say("the Sensors HAL's end not watched: " + e);
			}
		}

		public String name() {
			return "AIDL";
		}

		public boolean list(StringBuilder all) {
			return call(GET_SENSORS_LIST, null, p -> {
				final int n = p.readInt();
				for (int i = 0; i < n && n < 4096; i++) {
					if (p.readInt() == 0) {
						continue;
					}
					/* SensorInfo: handle, name, vendor, version, type, typeAsString, maxRange, ...; flags last */
					final int at = p.dataPosition(), size = p.readInt();
					final Info s = new Info();
					s.handle = p.readInt();
					s.name = text(p.readString());
					s.vendor = text(p.readString());
					s.version = p.readInt();
					s.type = p.readInt();
					s.typeAsString = text(p.readString());
					s.maxRange = p.readFloat();
					s.resolution = p.readFloat();
					s.power = p.readFloat();
					s.minDelay = p.readInt();
					s.fifoReserved = p.readInt();
					s.fifoMax = p.readInt();
					s.permission = text(p.readString());
					s.maxDelay = p.readInt();
					p.setDataPosition(at + size - 4);
					s.flags = p.readInt();
					listed(s, all);
					p.setDataPosition(at + size);
				}
			});
		}

		public boolean begin() {
			try {
				events = new Queue("darwin-sensor-events", EVENT_BYTES, EVENTS);
				wakeLocks = new Queue("darwin-sensor-wakelocks", 4, WAKE_LOCKS);
				final Callback callback = new Callback();
				if (!call(INITIALIZE, p -> {
					try {
						descriptor(p, events);
						descriptor(p, wakeLocks);
					} catch (IOException e) {
						throw new RuntimeException(e);
					}
					p.writeStrongBinder(callback);
				}, null)) {
					return false;
				}
			} catch (Exception e) {
				say("the queues: " + e);
				return false;
			}
			final Hal self = this;
			Thread reader = new Thread(() -> {
				while (hal == self) {
					SystemClock.sleep(fast ? 10 : 250);
					events.drain(PAYLOAD, wakeLocks);
				}
			}, "events");
			reader.setDaemon(true);
			reader.start();
			return true;
		}

		public boolean activate(int handle, boolean on) {
			return call(ACTIVATE, p -> {
				p.writeInt(handle);
				p.writeBoolean(on);
			}, null);
		}

		public boolean batch(int handle, long periodNs, long latencyNs) {
			return call(BATCH, p -> {
				p.writeInt(handle);
				p.writeLong(periodNs);
				p.writeLong(latencyNs);
			}, null);
		}

		static final class Callback extends Binder {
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
					if (code == GET_INTERFACE_VERSION || code == GET_INTERFACE_HASH) {
						data.enforceInterface(ICALLBACK);
						reply.writeNoException();
						if (code == GET_INTERFACE_VERSION) {
							reply.writeInt(1);
						} else {
							reply.writeString("");
						}
						return true;
					}
					if (code < FIRST_CALL_TRANSACTION || code > LAST_CALL_TRANSACTION) {
						return super.onTransact(code, data, reply, flags);
					}
				} catch (Exception e) {
					say("ISensorsCallback " + code + ": " + e);
				}
				reply.writeNoException();       /* (dynamic sensors: none of them is used) */
				return true;
			}
		}
	}

	/* --- HIDL: 2.x (a fast message queue) and 1.0 (poll) -------------------------------------------------------- */

	static final class Hidl implements Hal {
		static final int GET_SENSORS_LIST = 1, ACTIVATE = 3, INITIALIZE_OR_POLL = 4, BATCH = 5;
		static final int EVENT_BYTES = 80, PAYLOAD = 16, SENSOR_INFO_BYTES = 112;

		final IHwBinder binder;
		final boolean two;
		final String iface, icallback;
		Queue events, wakeLocks;
		volatile boolean dead;

		Hidl(IHwBinder binder, boolean two) {
			this.binder = binder;
			this.two = two;
			iface = two ? "android.hardware.sensors@2.0::ISensors" : "android.hardware.sensors@1.0::ISensors";
			icallback = "android.hardware.sensors@2.0::ISensorsCallback";
		}

		static Hidl find() {
			final String[] versions = { "2.1", "2.0", "1.0" };
			for (String v : versions) {
				try {
					/* (waited for where the manifest declares it, as an AIDL one) */
					IHwBinder b = HwBinder.getService("android.hardware.sensors@" + v + "::ISensors", "default", true);
					if (b != null) {
						final boolean two = v.charAt(0) == '2';
						return new Hidl(HwBinder.getService(two ? "android.hardware.sensors@2.0::ISensors"
						    : "android.hardware.sensors@1.0::ISensors", "default"), two);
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

		interface Reply {
			void read(HwParcel p);
		}

		/* a call: true where it went and its Result (when it has one) is OK */
		boolean call(int code, Args args, Reply reply, boolean result) {
			HwParcel req = new HwParcel(), rep = new HwParcel();

			req.writeInterfaceToken(iface);
			if (args != null) {
				args.write(req);
			}
			try {
				binder.transact(code, req, rep, 0);
				rep.verifySuccess();
				req.releaseTemporaryStorage();
				if (result) {
					final int r = rep.readInt32();
					if (r != 0) {
						say("ISensors call " + code + ": Result " + r);
						return false;
					}
				}
				if (reply != null) {
					reply.read(rep);
				}
				return true;
			} catch (Exception e) {
				say("ISensors call " + code + ": " + e);
				dead |= e instanceof android.os.DeadObjectException;
				return false;
			} finally {
				rep.release();
			}
		}

		public int kind() {
			return two ? HAL_HIDL2 : HAL_HIDL1;
		}

		public boolean dead() {
			return dead;
		}

		public void watch(Runnable gone) {
			try {
				binder.linkToDeath(cookie -> gone.run(), 0);
			} catch (Exception e) {
				say("the Sensors HAL's end not watched: " + e);
			}
		}

		public String name() {
			return two ? "HIDL 2.x" : "HIDL 1.0";
		}

		/* vec<SensorInfo@1.0>: the vector's header, then its elements of 112 bytes (SENSOR_INFO_AT), each string's
		 * buffer after them, read element by element as the generated code reads them */
		public boolean list(StringBuilder all) {
			return call(GET_SENSORS_LIST, null, p -> {
				HwBlob vec = p.readBuffer(16);
				final int n = vec.getInt32(8);
				HwBlob info = p.readEmbeddedBuffer((long)n * SENSOR_INFO_BYTES, vec.handle(), 0, true);
				for (int i = 0; i < n; i++) {
					final int at = i * SENSOR_INFO_BYTES;
					final Info s = new Info();
					s.handle = info.getInt32(at);
					s.name = string(p, info, at + 8);
					s.vendor = string(p, info, at + 24);
					s.version = info.getInt32(at + 40);
					s.type = info.getInt32(at + 44);
					s.typeAsString = string(p, info, at + 48);
					s.maxRange = info.getFloat(at + 64);
					s.resolution = info.getFloat(at + 68);
					s.power = info.getFloat(at + 72);
					s.minDelay = info.getInt32(at + 76);
					s.fifoReserved = info.getInt32(at + 80);
					s.fifoMax = info.getInt32(at + 84);
					s.permission = string(p, info, at + 88);
					s.maxDelay = info.getInt32(at + 104);
					s.flags = info.getInt32(at + 108);
					listed(s, all);
				}
			}, false);
		}

		static String string(HwParcel p, HwBlob blob, long at) {
			final String s = blob.getString(at);
			p.readEmbeddedBuffer(s.getBytes().length + 1, blob.handle(), at, false);
			return s;
		}

		public boolean begin() {
			if (!two) {
				/* 1.0: poll, which waits for the HAL's events, by a thread of its own */
				Thread poller = new Thread(() -> {
					while (hal == this) {
						if (!call(INITIALIZE_OR_POLL, p -> p.writeInt32(64), p -> {
							HwBlob vec = p.readBuffer(16);
							final int n = vec.getInt32(8);
							HwBlob ev = p.readEmbeddedBuffer((long)n * EVENT_BYTES, vec.handle(), 0, true);
							for (int i = 0; i < n; i++) {
								final int at = i * EVENT_BYTES;
								event(new Event() {
									public int i32(int o) { return ev.getInt32(at + o); }
									public long i64(int o) { return ev.getInt64(at + o); }
									public float f32(int o) { return ev.getFloat(at + o); }
									public byte i8(int o) { return ev.getInt8(at + o); }
								}, PAYLOAD);
							}
						}, true)) {
							SystemClock.sleep(1000);
						}
					}
				}, "poll");
				poller.setDaemon(true);
				poller.start();
				return true;
			}
			try {
				events = new Queue("darwin-sensor-events", EVENT_BYTES, EVENTS);
				wakeLocks = new Queue("darwin-sensor-wakelocks", 4, WAKE_LOCKS);
				final Callback callback = new Callback();
				if (!call(INITIALIZE_OR_POLL, p -> {
					p.writeBuffer(descriptor(events));
					p.writeBuffer(descriptor(wakeLocks));
					p.writeStrongBinder(callback);
				}, null, true)) {
					return false;
				}
			} catch (Exception e) {
				say("the queues: " + e);
				return false;
			}
			final Hal self = this;
			Thread reader = new Thread(() -> {
				while (hal == self) {
					SystemClock.sleep(fast ? 10 : 250);
					events.drain(PAYLOAD, wakeLocks);
				}
			}, "events");
			reader.setDaemon(true);
			reader.start();
			return true;
		}

		/*
		 * MQDescriptorSync: its grantors' vector (at 0: pointer, count at 8), its native handle (at 16), the quantum at
		 * 24, the flavour at 28 (kSynchronizedReadWrite, 1); a grantor: flags, fdIndex, offset, extent (at 16), 24 bytes
		 */
		static HwBlob descriptor(Queue q) {
			final int[][] g = q.grantors();
			HwBlob grantors = new HwBlob(24 * g.length), d = new HwBlob(32);
			for (int i = 0; i < g.length; i++) {
				grantors.putInt32(24 * i, 0);
				grantors.putInt32(24 * i + 4, 0);
				grantors.putInt32(24 * i + 8, g[i][0]);
				grantors.putInt64(24 * i + 16, g[i][1]);
			}
			d.putBlob(0, grantors);
			d.putInt32(8, g.length);
			d.putBool(12, false);
			d.putNativeHandle(16, new NativeHandle(q.raw, false));
			d.putInt32(24, q.quantum);
			d.putInt32(28, 1);
			return d;
		}

		public boolean activate(int handle, boolean on) {
			return call(ACTIVATE, p -> {
				p.writeInt32(handle);
				p.writeBool(on);
			}, null, true);
		}

		public boolean batch(int handle, long periodNs, long latencyNs) {
			return call(BATCH, p -> {
				p.writeInt32(handle);
				p.writeInt64(periodNs);
				p.writeInt64(latencyNs);
			}, null, true);
		}

		/* ISensorsCallback@2.0: dynamic sensors, none of them used; and what any HIDL object answers */
		final class Callback extends HwBinder {
			@Override
			public IHwInterface queryLocalInterface(String descriptor) {
				return null;
			}

			@Override
			public void onTransact(int code, HwParcel req, HwParcel reply, int flags) {
				if (code == B_CHAIN) {
					req.enforceInterface(IBASE);
					ArrayList<String> chain = new ArrayList<>();
					chain.add(icallback);
					chain.add(IBASE);
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.writeStringVector(chain);
					reply.send();
					return;
				}
				if (code == B_DESCRIPTOR) {
					req.enforceInterface(IBASE);
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.writeString(icallback);
					reply.send();
					return;
				}
				if ((flags & FLAG_ONEWAY) == 0) {
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.send();
				}
			}
		}
	}

	/* --- the flashlight: the camera server's torch --------------------------------------------------------------- */

	static final Binder torchToken = new Binder();
	static String torchCamera;
	static boolean torchOn;
	static int torchMax = -1, torchStrength;        /* the camera's most strength (-1: not looked yet), the one set */
	/* (the levels by the LED's sysfs: the torch LEDs the camera server lit, and the current it lit each at) */
	static final ArrayList<String> torchLeds = new ArrayList<>();
	static final ArrayList<Integer> torchCaps = new ArrayList<>();
	static int torchLedLevel = -1;
	/* (the most current each LED was seen lit at: a HAL that does not set it again at the next switch-on would have the
	 * level just set read for Android's, and the levels shrink at every switch-on) */
	static final java.util.HashMap<String, Integer> torchCapOf = new java.util.HashMap<>();

	static int readInt(String path) {
		try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(path))) {
			return Integer.parseInt(r.readLine().trim());
		} catch (Exception e) {
			return -1;
		}
	}

	static boolean writeInt(String path, int value) {
		try (FileOutputStream w = new FileOutputStream(path)) {
			w.write((value + "\n").getBytes());
			return true;
		} catch (Exception e) {
			return false;
		}
	}

	/* the torch LEDs the camera server has just lit, each with its current: Android's own */
	static void torchLedsLit() {
		torchLeds.clear();
		torchCaps.clear();
		final java.io.File[] all = new java.io.File("/sys/class/leds").listFiles();
		for (int tries = 0; tries < 10 && torchLeds.isEmpty() && all != null; tries++) {
			for (java.io.File f : all) {
				if (!f.getName().contains("torch")) {
					continue;
				}
				final String path = f.getPath() + "/brightness";
				final int now = readInt(path);
				if (now > 0) {
					final int cap = Math.max(now, torchCapOf.getOrDefault(path, 0));
					torchCapOf.put(path, cap);
					torchLeds.add(path);
					torchCaps.add(cap);
				}
			}
			if (torchLeds.isEmpty()) {
				SystemClock.sleep(50);     /* (the HAL lights it a moment after it answers) */
			}
		}
		say("the torch: " + (torchLeds.isEmpty() ? "no torch LED of Linux's lit: on or off" : "levels by "
		    + torchLeds + " up to " + torchCaps + " (Android's)"));
	}

	/* Darwin's level, 0 to 1000, on the torch LEDs: a share of Android's current, at least 1 */
	static void torchLedLevel(int level) {
		if (level == torchLedLevel) {
			return;
		}
		torchLedLevel = level;
		for (int i = 0; i < torchLeds.size(); i++) {
			final int cap = torchCaps.get(i), value = Math.max(1, (cap * Math.min(level, 1000) + 500) / 1000);
			if (!writeInt(torchLeds.get(i), value)) {
				say("the torch: " + torchLeds.get(i) + " not written");
			}
		}
	}

	/* whether the framework has the camera server's interface with a torch: the kernel is then told of a flashlight */
	static boolean torchThere() {
		try {
			for (java.lang.reflect.Method m : Class.forName("android.hardware.ICameraService").getMethods()) {
				if (m.getName().equals("setTorchMode")) {
					return true;
				}
			}
		} catch (Exception e) {
			/* (none) */
		}
		return false;
	}

	/* ICameraService.setTorchMode(camera, on, ...): its arguments by their types; true where it was taken */
	static boolean torchMode(Object service, java.lang.reflect.Method m, String camera, boolean on) {
		return torchCall(service, m, camera, on, 0) != null;
	}

	/*
	 * A method of ICameraService about a camera: its arguments by their types -- the camera, `flag' for a boolean,
	 * `number' for the first number (setTorchMode: none; turnOnTorchWithStrengthLevel: the strength;
	 * getCameraCharacteristics: the target SDK) and 0 for the others, a token of ours, this process's attribution. Its
	 * answer (a void one's: the method itself), or null where it failed.
	 */
	static Object torchCall(Object service, java.lang.reflect.Method m, String camera, boolean flag, int number) {
		final Class<?>[] types = m.getParameterTypes();
		final Object[] args = new Object[types.length];
		boolean numbered = false;
		for (int i = 0; i < types.length; i++) {
			final Class<?> t = types[i];
			if (t == String.class) {
				args[i] = camera;
			} else if (t == boolean.class) {
				args[i] = flag;
			} else if (t == int.class) {
				args[i] = numbered ? 0 : number;
				numbered = true;
			} else if (IBinder.class.isAssignableFrom(t)) {
				args[i] = torchToken;
			} else if (t.getName().equals("android.content.AttributionSourceState")) {
				try {
					/* (this process; its arrays empty, not null: the camera server refuses a null one, EX_NULL_POINTER) */
					Object a = t.getConstructor().newInstance();
					t.getField("uid").setInt(a, android.os.Process.myUid());
					t.getField("pid").setInt(a, android.os.Process.myPid());
					for (java.lang.reflect.Field f : t.getFields()) {
						if (f.getType().isArray() && f.get(a) == null) {
							f.set(a, java.lang.reflect.Array.newInstance(f.getType().getComponentType(), 0));
						}
					}
					args[i] = a;
				} catch (Exception e) {
					args[i] = null;
				}
			} else if (!t.isPrimitive()) {
				/* (another parcelable a newer Android added -- Android 17's CameraCompatibilityInfo: as it is made by
				 * default, its own constructor's or its Builder's, rather than null, which the camera server refuses) */
				args[i] = byDefault(t);
			}
		}
		try {
			final Object r = m.invoke(service, args);
			return r != null ? r : m;
		} catch (java.lang.reflect.InvocationTargetException e) {
			if (testing) {
				StringBuilder where = new StringBuilder();
				for (StackTraceElement f : e.getCause().getStackTrace()) {
					if (where.length() < 400) {
						where.append(" < ").append(f);
					}
				}
				say("the camera server's " + m.getName() + " of camera " + camera + ": " + e.getCause() + where);
			}
			return null;
		} catch (Exception e) {
			say("the torch: " + e);
			return null;
		}
	}

	static Object byDefault(Class<?> t) {
		try {
			java.lang.reflect.Constructor<?> c = t.getDeclaredConstructor();
			c.setAccessible(true);
			return c.newInstance();
		} catch (Exception e) {
			/* (none such) */
		}
		try {
			Class<?> b = Class.forName(t.getName() + "$Builder");
			java.lang.reflect.Constructor<?> c = b.getDeclaredConstructor();
			c.setAccessible(true);
			return b.getMethod("build").invoke(c.newInstance());
		} catch (Exception e) {
			return null;
		}
	}

	static java.lang.reflect.Method method(Object service, String name) {
		for (java.lang.reflect.Method x : service.getClass().getMethods()) {
			if (x.getName().equals(name)) {
				return x;
			}
		}
		return null;
	}

	/* a characteristic of the camera's, by CameraCharacteristics' key's name: null where there is none */
	static Object characteristic(Object metadata, String key) {
		try {
			Object k = android.hardware.camera2.CameraCharacteristics.class.getField(key).get(null);
			for (java.lang.reflect.Method g : metadata.getClass().getMethods()) {
				if (g.getName().equals("get") && g.getParameterCount() == 1
				    && g.getParameterTypes()[0] == android.hardware.camera2.CameraCharacteristics.Key.class) {
					return g.invoke(metadata, k);
				}
			}
		} catch (Exception e) {
			/* (none) */
		}
		return null;
	}

	/* the camera with a flash, and its torch's most strength (1: no levels) */
	static void torchLook(Object service) {
		torchMax = 1;
		final java.lang.reflect.Method get = method(service, "getCameraCharacteristics");
		for (int id = 0; id < 8 && get != null; id++) {
			final Object metadata = torchCall(service, get, Integer.toString(id), false, android.os.Build.VERSION.SDK_INT);
			if (metadata == null || metadata == get) {
				continue;
			}
			if (!Boolean.TRUE.equals(characteristic(metadata, "FLASH_INFO_AVAILABLE"))) {
				continue;
			}
			torchCamera = Integer.toString(id);
			/* (Android 15's key, android.flash.torchStrengthMaxLevel, which redwood's camera has; else Android 13's,
			 * android.flash.info.strengthMaximumLevel) */
			Object max = characteristic(metadata, "FLASH_TORCH_STRENGTH_MAX_LEVEL");
			if (!(max instanceof Integer) || (Integer)max <= 1) {
				max = characteristic(metadata, "FLASH_INFO_STRENGTH_MAXIMUM_LEVEL");
			}
			torchMax = max instanceof Integer && (Integer)max > 1 ? (Integer)max : 1;
			if (testing) {
				say("the torch's characteristics: FLASH_TORCH_STRENGTH_MAX_LEVEL " + characteristic(metadata,
				    "FLASH_TORCH_STRENGTH_MAX_LEVEL") + ", FLASH_INFO_STRENGTH_MAXIMUM_LEVEL " + characteristic(metadata,
				    "FLASH_INFO_STRENGTH_MAXIMUM_LEVEL") + ", metadata " + metadata.getClass().getName());
			}
			break;
		}
		say("the torch: " + (torchCamera != null ? "camera " + torchCamera + "'s, " + (torchMax > 1 ? "levels 1 to " + torchMax
		    : "on or off") : "no camera says it has a flash: the first that takes it"));
	}

	/*
	 * The level asked for, set by one thread: a thread for each passed the others, and the torch could stay on after it was
	 * switched off, or at another level than the slider's last. Levels that came while one was being set are not made up for.
	 */
	static final java.util.concurrent.atomic.AtomicInteger torchWanted = new java.util.concurrent.atomic.AtomicInteger();
	static final java.util.concurrent.ExecutorService torchThread = java.util.concurrent.Executors.newSingleThreadExecutor();

	static void torchAsked(int level) {
		/* (the same one again too: the camera server may not have been there before) */
		torchWanted.set(level);
		torchThread.execute(() -> torch(torchWanted.get()));
	}

	/* (by one thread; without the sensors' lock: the LED is waited for, half a second at worst) */
	static void torch(int level) {
		final boolean on = level > 0;
		/* (on already, without the camera server's levels: the level on the LEDs) */
		if (on && torchOn && torchMax <= 1) {
			if (!torchLeds.isEmpty()) {
				torchLedLevel(level);
			}
			return;
		}
		if (on == torchOn && (!on || torchMax <= 1 || strength(level) == torchStrength)) {
			return;
		}
		try {
			IBinder b = (IBinder)Class.forName("android.os.ServiceManager").getMethod("checkService", String.class)
			    .invoke(null, "media.camera");
			if (b == null) {
				say("the torch: no camera server");
				return;
			}
			Object service = Class.forName("android.hardware.ICameraService$Stub").getMethod("asInterface", IBinder.class)
			    .invoke(null, b);
			java.lang.reflect.Method m = method(service, "setTorchMode");
			if (m == null) {
				return;
			}
			if (torchMax < 0) {
				torchLook(service);
			}
			/* (with levels: on at its strength, or a new strength while on) */
			final java.lang.reflect.Method strength = method(service, "turnOnTorchWithStrengthLevel");
			if (on && torchMax > 1 && strength != null && torchCamera != null) {
				final int s = strength(level);
				if (torchCall(service, strength, torchCamera, false, s) != null) {
					torchOn = true;
					torchStrength = s;
					say("the torch on (camera " + torchCamera + ") at " + s + " of " + torchMax);
					return;
				}
			}
			if (torchCamera != null && torchMode(service, m, torchCamera, on)) {
				torchOn = on;
				if (on && torchMax <= 1) {
					torchLedsLit();
					torchLedLevel = -1;
					torchLedLevel(level);
				} else if (!on) {
					/*
					 * (the LEDs' current given back, Android's, once the camera server has switched them off -- as the
					 * HAL left them before: Qualcomm's driver only sets a torch LED's target then, the switch lights it)
					 */
					for (int i = 0; i < torchLeds.size(); i++) {
						writeInt(torchLeds.get(i), torchCaps.get(i));
					}
					torchLedLevel = -1;
				}
			} else if (on) {
				for (int id = 0; id < 8 && !torchOn; id++) {
					if (torchMode(service, m, Integer.toString(id), true)) {
						torchCamera = Integer.toString(id);
						torchOn = true;
						if (torchMax <= 1) {
							torchLedsLit();
							torchLedLevel = -1;
							torchLedLevel(level);
						}
					}
				}
			}
			say("the torch " + (torchOn ? "on (camera " + torchCamera + ")" : on ? "not taken by any camera" : "off"));
		} catch (Exception e) {
			say("the torch: " + e);
		}
	}

	/* Darwin's level, 0 to 1000, as the camera's strength, 1 to its most */
	static int strength(int level) {
		return Math.max(1, Math.min(torchMax, (level * torchMax + 500) / 1000));
	}

	/* --- the run ----------------------------------------------------------------------------------------------- */

	/*
	 * darwin-launcher's socket, fd 3, kept for as long as this runs: a ParcelFileDescriptor no longer referenced
	 * closes its descriptor when the collector finalizes it, and the next write to the kernel failed (EBADF:
	 * darwin-sensord ended so, minutes into a run, once the events it passed on had the collector running)
	 */
	static ParcelFileDescriptor channel;

	public static void main(String[] argv) throws Exception {
		testing = argv.length > 0 && argv[0].equals("-t");
		final int seconds = testing && argv.length > 1 ? Integer.parseInt(argv[1]) : 10;
		FileInputStream in = null;

		for (int k = 0; k < KINDS; k++) {
			sensor[k] = new Sensor();
		}
		if (!testing) {
			channel = ParcelFileDescriptor.adoptFd(3);
			FileDescriptor fd = channel.getFileDescriptor();
			in = new FileInputStream(fd);
			out = new FileOutputStream(fd);
		}
		HwBinder.configureRpcThreadpool(2, true);
		Thread pool = new Thread(HwBinder::joinRpcThreadpool, "hwbinder");
		pool.setDaemon(true);
		pool.start();

		final StringBuilder all = testing ? new StringBuilder() : null;
		final boolean began = connect(all);
		int have = 0;
		for (int k = 0; k < KINDS; k++) {
			have |= sensor[k].handle >= 0 ? 1 << k : 0;
		}
		say(hal == null ? "no Sensors HAL (neither AIDL nor HIDL): no sensors"
		    : "the Sensors HAL, " + hal.name() + ": " + (began ? "its events taken" : "its events refused") + "; sensors 0x"
		    + Integer.toHexString(have) + (all != null ? all : ""));
		/* (no sensors: the flashlight may still be there, and is served all the same) */
		final boolean sensors = began && have != 0;
		send(GSI_SENSOR_HELLO, sensors ? hal.kind() : HAL_NONE, (sensors ? have : 0) | (torchThere() ? HAS_TORCH : 0), 0, 0, 0, 0);
		if (sensors) {
			for (int k = 0; k < KINDS; k++) {
				if (sensor[k].handle >= 0) {
					send(GSI_SENSOR_FOUND, k, AT_A_RATE[k] ? Float.floatToRawIntBits(RATE_HZ) : 0, 0, 0, 0, 0);
				}
			}
			follow(0);
		} else if (testing) {
			System.exit(1);
		}

		if (!testing) {
			try {
				manager = new Manager();
				manager.registerService("default");
				say("Android's sensor manager served (ISensorManager@1.0, for the vendor's processes): " + infos.size()
				    + " sensors");
			} catch (Exception e) {
				say("Android's sensor manager not served: " + e);
			}
		}

		if (testing) {
			if (torchThere()) {
				/* (the call with a level, on a camera without levels too: the camera server's answer says it was read) */
				try {
					IBinder b = (IBinder)Class.forName("android.os.ServiceManager").getMethod("checkService", String.class)
					    .invoke(null, "media.camera");
					Object service = Class.forName("android.hardware.ICameraService$Stub").getMethod("asInterface",
					    IBinder.class).invoke(null, b);
					java.lang.reflect.Method m = method(service, "turnOnTorchWithStrengthLevel");
					if (m != null) {
						say("turnOnTorchWithStrengthLevel(\"0\", 1): " + (torchCall(service, m, "0", false, 1) != null ? "taken"
						    : "refused (above)"));
						torchCall(service, method(service, "setTorchMode"), "0", false, 0);
					}
				} catch (Exception e) {
					say("the level's call: " + e);
				}
				for (int level : new int[] { 250, 1000, 500, 100, 0 }) {
					torch(level);
					SystemClock.sleep(1200);
					for (String led : torchLeds) {
						say("  level " + level + ": " + led + " " + readInt(led));
					}
				}
			}
			SystemClock.sleep(seconds * 1000L);
			follow(0);
			StringBuilder counts = new StringBuilder();
			for (int k = 0; k < KINDS; k++) {
				if (sensor[k].handle >= 0) {
					counts.append(String.format(" %s %d", NAME[k], samples[k]));
				}
			}
			synchronized (Sensord.class) {
				for (int k = 0; k < KINDS; k++) {
					if ((active & 1 << k) != 0) {
						hal.activate(sensor[k].handle, false);
					}
				}
			}
			say("samples in " + seconds + " s:" + counts);
			System.exit(0);
		}

		/* Darwin's wish, as the kernel passes it on; the end when darwin-launcher goes */
		final byte[] buf = new byte[MSG];
		for (;;) {
			final int n = in.read(buf);
			if (n <= 0) {
				break;
			}
			ByteBuffer b = ByteBuffer.wrap(buf).order(ByteOrder.LITTLE_ENDIAN);
			if (n == MSG && b.getInt(0) == GSI_SENSOR_MAGIC && b.getInt(4) == GSI_SENSOR_WANT && sensors) {
				follow(b.getInt(8));
			} else if (n == MSG && b.getInt(0) == GSI_SENSOR_MAGIC && b.getInt(4) == GSI_SENSOR_TORCH) {
				torchAsked(b.getInt(8));
			}
		}
		say("darwin-launcher is gone: the end");
		System.exit(0);
	}
}
