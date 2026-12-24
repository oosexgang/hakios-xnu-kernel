/*
 * darwin-btd: the Bluetooth controller of the phone Darwin runs on as a process of Linux (gsi), through Android's
 * Bluetooth HAL (osfmk/gsi/gsi_bt.h).
 *
 * darwin-launcher runs it with app_process (CLASSPATH its dex), its end of their socket on GSI_BT_BTD_FD. Android's own
 * Bluetooth stack is the Bluetooth app's, which the GSI does not run; this takes its place at the HAL: it initialises
 * the HAL
 * -- the vendor's, which powers the controller, loads its firmware and keeps its transport -- with a callback of its
 * own, says to the kernel whether that came through (GSI_BT_HELLO), and from then on carries HCI's packets: what the
 * kernel sends, an H4 packet a message (its type first), to the HAL's sendHciCommand, sendAclData, sendScoData or
 * sendIsoData; what the HAL's callback is given, to the kernel with its type before it. When darwin-launcher goes, the
 * HAL is closed.
 *
 * The HAL is whichever the vendor has, tried in this order:
 *   AIDL  android.hardware.bluetooth.IBluetoothHci/default (Android 14's vendors on), where the device's VINTF
 *         manifest declares it. Calls by transaction number, in IBluetoothHci.aidl's order (close 1, initialize 2,
 *         sendAclData 3, sendHciCommand 4, sendIsoData 5, sendScoData 6), the callback's in
 *         IBluetoothHciCallbacks.aidl's (aclDataReceived 1, hciEventReceived 2, initializationComplete 3,
 *         isoDataReceived 4, scoDataReceived 5); a packet is a byte[]. The callback is marked VINTF-stable, as a
 *         @VintfStability stub marks itself, or the vendor's HAL could not call it; it says it is version 1.
 *   HIDL  IBluetoothHci@1.0 over hwbinder, which every HIDL Bluetooth HAL serves (the 1.1 ones too: ISO data, LE
 *         Audio's, is not carried there). Methods in IBluetoothHci.hal's order (initialize 1, sendHciCommand 2,
 *         sendAclData 3, sendScoData 4, close 5), the callback's in IBluetoothHciCallbacks.hal's
 *         (initializationComplete 1, hciEventReceived 2, aclDataReceived 3, scoDataReceived 4); a packet is a
 *         vec<uint8_t>, read and written with the framework's hidden android.os.HwParcel (../gnssd/stubs declares it
 *         for the compiler alone). A callback answers what any HIDL object answers (IBase: its descriptors), and
 *         every call that is not one-way.
 *
 *   darwin-btd             (darwin-launcher's)
 *   darwin-btd -t          (by hand, as root, with Android's Bluetooth off: the HAL initialised, the controller reset
 *                          and asked its version and address, which are printed; the HAL closed)
 */
package darwin;

import android.os.Binder;
import android.os.HwBinder;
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
import java.util.ArrayList;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

public final class Btd {
	/* osfmk/gsi/gsi_bt.h */
	static final int GSI_BT_HELLO = 0xf1, GSI_BT_OK = 0, GSI_BT_NO_HAL = 1, GSI_BT_HAL_FAILED = 2;
	static final int GSI_BT_PACKET_MOST = 1 + 4 + 0x3fff;
	/* H4's packet types */
	static final int H4_COMMAND = 1, H4_ACL = 2, H4_SCO = 3, H4_EVENT = 4, H4_ISO = 5;

	static final long INITIALIZE_WAIT_MS = 15_000;

	/* the HAL, HIDL's or AIDL's */
	interface Hal {
		String name();
		int version();                          /* HELLO's: HIDL major * 10 + minor; AIDL 100 + its version */
		boolean initialize();                   /* the call made: its answer comes to the callback */
		boolean send(int type, byte[] packet, int offset, int length);
		void close();
	}

	static Hal hal;
	static FileOutputStream out;
	static boolean testing;
	static volatile int initialized = -1;   /* initializationComplete's status (-1: not yet) */
	static final CountDownLatch initializing = new CountDownLatch(1);
	static long toKernel, fromKernel, refused;

	static void say(String s) {
		System.err.println("darwin-btd: " + s);
	}

	/*
	 * An AIDL HAL's service: waited for (30 s at most) where the device's VINTF manifest declares it -- in the GSI this
	 * starts with Android's HALs, which register as they come up -- else none.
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
		if (!declared) {
			return null;
		}
		for (int i = 0; ; i++) {
			final IBinder b = (IBinder)check.invoke(null, name);
			if (b != null || i == 120) {
				if (b == null) {
					say(name + " declared, not there after 30 s");
				}
				return b;
			}
			SystemClock.sleep(250);
		}
	}

	/* --- to the kernel ----------------------------------------------------------------------------------------- */

	static final Object sending = new Object();

	static void hello(int status, int version) {
		if (testing) {
			return;
		}
		synchronized (sending) {
			try {
				out.write(new byte[] { (byte)GSI_BT_HELLO, (byte)status, (byte)version });
			} catch (IOException e) {
				say("darwin-launcher is gone: " + e.getMessage());
				System.exit(0);
			}
		}
	}

	/* a packet of the controller's, with its H4 type before it */
	static void fromController(int type, byte[] packet) {
		if (testing) {
			heard(type, packet);
			return;
		}
		final byte[] m = new byte[packet.length + 1];
		m[0] = (byte)type;
		System.arraycopy(packet, 0, m, 1, packet.length);
		synchronized (sending) {
			try {
				out.write(m);
				toKernel++;
			} catch (IOException e) {
				say("darwin-launcher is gone: " + e.getMessage());
				hal.close();
				System.exit(0);
			}
		}
	}

	static void initializationComplete(int status) {
		initialized = status;
		initializing.countDown();
	}

	/* --- HIDL: IBluetoothHci@1.0 ------------------------------------------------------------------------------ */

	static final class Hidl implements Hal {
		static final String IHCI = "android.hardware.bluetooth@1.0::IBluetoothHci";
		static final String ICALLBACKS = "android.hardware.bluetooth@1.0::IBluetoothHciCallbacks";
		static final String IBASE = "android.hidl.base@1.0::IBase";
		static final int INITIALIZE = 1, SEND_HCI_COMMAND = 2, SEND_ACL_DATA = 3, SEND_SCO_DATA = 4, CLOSE = 5;
		static final int CB_INITIALIZATION_COMPLETE = 1, CB_HCI_EVENT = 2, CB_ACL_DATA = 3, CB_SCO_DATA = 4;
		static final int B_CHAIN = 0x0f43484e, B_DESCRIPTOR = 0x0f445343;
		static final int FLAG_ONEWAY = 1;

		final IHwBinder hci;
		final int version;
		final Callbacks callbacks = new Callbacks();

		Hidl(IHwBinder hci, int version) {
			this.hci = hci;
			this.version = version;
		}

		static Hidl find() {
			final String[] versions = { "1.1", "1.0" };
			for (String v : versions) {
				try {
					/* (waited for where the manifest declares it: the GSI starts with Android's HALs) */
					if (HwBinder.getService("android.hardware.bluetooth@" + v + "::IBluetoothHci", "default", true) != null) {
						return new Hidl(HwBinder.getService(IHCI, "default"), (v.charAt(0) - '0') * 10 + (v.charAt(2) - '0'));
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

		boolean call(int code, Args args) {
			HwParcel req = new HwParcel(), reply = new HwParcel();

			req.writeInterfaceToken(IHCI);
			if (args != null) {
				args.write(req);
			}
			try {
				hci.transact(code, req, reply, 0);
				reply.verifySuccess();
				req.releaseTemporaryStorage();
				return true;
			} catch (Exception e) {
				say("IBluetoothHci@1.0 call " + code + ": " + e);
				return false;
			} finally {
				reply.release();
			}
		}

		static ArrayList<Byte> vector(byte[] packet, int offset, int length) {
			ArrayList<Byte> v = new ArrayList<>(length);
			for (int i = 0; i < length; i++) {
				v.add(packet[offset + i]);
			}
			return v;
		}

		static byte[] bytes(ArrayList<Byte> v) {
			final byte[] b = new byte[v.size()];
			for (int i = 0; i < b.length; i++) {
				b[i] = v.get(i);
			}
			return b;
		}

		public String name() {
			return "HIDL " + version / 10 + "." + version % 10;
		}

		public int version() {
			return version;
		}

		public boolean initialize() {
			return call(INITIALIZE, p -> p.writeStrongBinder(callbacks));
		}

		public boolean send(int type, byte[] packet, int offset, int length) {
			final int code = type == H4_COMMAND ? SEND_HCI_COMMAND : type == H4_ACL ? SEND_ACL_DATA :
			    type == H4_SCO ? SEND_SCO_DATA : 0;
			if (code == 0) {
				return false;           /* (ISO: not in @1.0) */
			}
			final ArrayList<Byte> v = vector(packet, offset, length);
			return call(code, p -> p.writeInt8Vector(v));
		}

		public void close() {
			call(CLOSE, null);
		}

		final class Callbacks extends HwBinder {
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
					chain.add(ICALLBACKS);
					chain.add(IBASE);
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.writeStringVector(chain);
					reply.send();
					return;
				}
				case B_DESCRIPTOR:
					req.enforceInterface(IBASE);
					reply.writeStatus(HwParcel.STATUS_SUCCESS);
					reply.writeString(ICALLBACKS);
					reply.send();
					return;
				case CB_INITIALIZATION_COMPLETE:
					req.enforceInterface(ICALLBACKS);
					initializationComplete(req.readInt32());
					break;
				case CB_HCI_EVENT:
					req.enforceInterface(ICALLBACKS);
					fromController(H4_EVENT, bytes(req.readInt8Vector()));
					break;
				case CB_ACL_DATA:
					req.enforceInterface(ICALLBACKS);
					fromController(H4_ACL, bytes(req.readInt8Vector()));
					break;
				case CB_SCO_DATA:
					req.enforceInterface(ICALLBACKS);
					fromController(H4_SCO, bytes(req.readInt8Vector()));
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

	/* --- AIDL: android.hardware.bluetooth.IBluetoothHci ------------------------------------------------------------ */

	static final class Aidl implements Hal {
		static final String SERVICE = "android.hardware.bluetooth.IBluetoothHci/default";
		static final String IHCI = "android.hardware.bluetooth.IBluetoothHci";
		static final String ICALLBACKS = "android.hardware.bluetooth.IBluetoothHciCallbacks";
		static final int CLOSE = 1, INITIALIZE = 2, SEND_ACL_DATA = 3, SEND_HCI_COMMAND = 4, SEND_ISO_DATA = 5,
		    SEND_SCO_DATA = 6;
		static final int CB_ACL_DATA = 1, CB_HCI_EVENT = 2, CB_INITIALIZATION_COMPLETE = 3, CB_ISO_DATA = 4,
		    CB_SCO_DATA = 5;
		static final int GET_INTERFACE_VERSION = 0x00fffffe, GET_INTERFACE_HASH = 0x00fffffd;
		static final int CALLBACKS_VERSION = 1;

		final IBinder hci;
		int version;
		final Callbacks callbacks = new Callbacks();

		Aidl(IBinder hci) {
			this.hci = hci;
		}

		static Aidl find() {
			try {
				IBinder b = declaredService(SERVICE);
				if (b == null) {
					return null;
				}
				Aidl a = new Aidl(b);
				a.version = a.interfaceVersion();
				return a;
			} catch (Exception e) {
				say("AIDL Bluetooth HAL: " + e);
				return null;
			}
		}

		interface Args {
			void write(Parcel p);
		}

		boolean call(int code, Args args) {
			Parcel req = Parcel.obtain(), reply = Parcel.obtain();

			try {
				req.writeInterfaceToken(IHCI);
				if (args != null) {
					args.write(req);
				}
				hci.transact(code, req, reply, 0);
				reply.readException();
				return true;
			} catch (Exception e) {
				say("IBluetoothHci call " + code + ": " + e);
				return false;
			} finally {
				req.recycle();
				reply.recycle();
			}
		}

		int interfaceVersion() {
			Parcel req = Parcel.obtain(), reply = Parcel.obtain();

			try {
				req.writeInterfaceToken(IHCI);
				hci.transact(GET_INTERFACE_VERSION, req, reply, 0);
				reply.readException();
				return reply.readInt();
			} catch (Exception e) {
				say("IBluetoothHci's version: " + e);
				return 0;
			} finally {
				req.recycle();
				reply.recycle();
			}
		}

		public String name() {
			return "AIDL version " + version;
		}

		public int version() {
			return 100 + version;
		}

		public boolean initialize() {
			return call(INITIALIZE, p -> p.writeStrongBinder(callbacks));
		}

		public boolean send(int type, byte[] packet, int offset, int length) {
			final int code = type == H4_COMMAND ? SEND_HCI_COMMAND : type == H4_ACL ? SEND_ACL_DATA :
			    type == H4_SCO ? SEND_SCO_DATA : type == H4_ISO ? SEND_ISO_DATA : 0;
			if (code == 0) {
				return false;
			}
			return call(code, p -> p.writeByteArray(packet, offset, length));
		}

		public void close() {
			call(CLOSE, null);
		}

		final class Callbacks extends Binder {
			Callbacks() {
				/* as a @VintfStability stub marks itself: else the vendor's HAL may not call it */
				try {
					Binder.class.getMethod("markVintfStability").invoke(this);
				} catch (Exception e) {
					say("the callback not marked VINTF-stable: " + e);
				}
				attachInterface(null, ICALLBACKS);
			}

			@Override
			protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) {
				try {
					if (code == GET_INTERFACE_VERSION) {
						data.enforceInterface(ICALLBACKS);
						reply.writeNoException();
						reply.writeInt(CALLBACKS_VERSION);
						return true;
					}
					if (code == GET_INTERFACE_HASH) {
						data.enforceInterface(ICALLBACKS);
						reply.writeNoException();
						reply.writeString("");
						return true;
					}
					if (code < FIRST_CALL_TRANSACTION || code > LAST_CALL_TRANSACTION) {
						return super.onTransact(code, data, reply, flags);
					}
					data.enforceInterface(ICALLBACKS);
					switch (code) {
					case CB_INITIALIZATION_COMPLETE:
						initializationComplete(data.readInt());
						break;
					case CB_HCI_EVENT:
						fromController(H4_EVENT, data.createByteArray());
						break;
					case CB_ACL_DATA:
						fromController(H4_ACL, data.createByteArray());
						break;
					case CB_SCO_DATA:
						fromController(H4_SCO, data.createByteArray());
						break;
					case CB_ISO_DATA:
						fromController(H4_ISO, data.createByteArray());
						break;
					default:
						break;
					}
				} catch (Exception e) {
					say("IBluetoothHciCallbacks " + code + ": " + e);
				}
				reply.writeNoException();
				return true;
			}
		}
	}

	/* --- -t: the controller reset and asked who it is -------------------------------------------------------------- */

	static final CountDownLatch answered = new CountDownLatch(3);

	static void heard(int type, byte[] p) {
		/* Command Complete (0x0e): its length, the commands allowed, the opcode, the status, the return parameters */
		if (type != H4_EVENT || p.length < 6 || (p[0] & 0xff) != 0x0e) {
			say("an event " + (p.length > 0 ? String.format("0x%02x", p[0] & 0xff) : "") + " of " + p.length + " bytes");
			return;
		}
		final int opcode = (p[3] & 0xff) | (p[4] & 0xff) << 8, status = p[5] & 0xff;
		if (opcode == 0x0c03) {
			say("Reset: status " + status);
		} else if (opcode == 0x1001 && p.length >= 14) {
			say(String.format("Read Local Version Information: status %d, HCI %d.%04x, LMP %d.%04x, manufacturer %d", status,
			    p[6] & 0xff, (p[7] & 0xff) | (p[8] & 0xff) << 8, p[9] & 0xff, (p[12] & 0xff) | (p[13] & 0xff) << 8,
			    (p[10] & 0xff) | (p[11] & 0xff) << 8));
		} else if (opcode == 0x1009 && p.length >= 12) {
			say(String.format("Read BD_ADDR: status %d, %02x:%02x:%02x:%02x:%02x:%02x", status, p[11] & 0xff,
			    p[10] & 0xff, p[9] & 0xff, p[8] & 0xff, p[7] & 0xff, p[6] & 0xff));
		} else {
			say(String.format("Command Complete 0x%04x: status %d", opcode, status));
			return;
		}
		answered.countDown();
	}

	/* --- the start, and the packets the kernel sends --------------------------------------------------------------- */

	/*
	 * darwin-launcher's socket, fd 3, kept for as long as this runs: a ParcelFileDescriptor no longer referenced
	 * closes its descriptor when the collector finalizes it, and the next write to the kernel failed (EBADF:
	 * darwin-sensord ended so, minutes into a run, once the events it passed on had the collector running)
	 */
	static ParcelFileDescriptor channel;

	public static void main(String[] argv) throws Exception {
		testing = argv.length > 0 && argv[0].equals("-t");
		FileInputStream in = null;

		if (!testing) {
			channel = ParcelFileDescriptor.adoptFd(3);
			FileDescriptor fd = channel.getFileDescriptor();
			in = new FileInputStream(fd);
			out = new FileOutputStream(fd);
		}
		/* (threads for the callback: hwbinder's for HIDL, binder's for AIDL -- app_process starts the latter) */
		HwBinder.configureRpcThreadpool(2, true);
		Thread pool = new Thread(HwBinder::joinRpcThreadpool, "hwbinder");
		pool.setDaemon(true);
		pool.start();

		hal = Aidl.find();
		if (hal == null) {
			hal = Hidl.find();
		}
		int status = GSI_BT_NO_HAL;
		if (hal != null) {
			final long t0 = SystemClock.elapsedRealtime();
			status = hal.initialize() && initializing.await(INITIALIZE_WAIT_MS, TimeUnit.MILLISECONDS) && initialized == 0 ?
			    GSI_BT_OK : GSI_BT_HAL_FAILED;
			say("the Bluetooth HAL, " + hal.name() + ": " + (status == GSI_BT_OK ? "initialised" : initialized >= 0 ?
			    "initialisation failed, status " + initialized : "no answer to initialize") + " in " +
			    (SystemClock.elapsedRealtime() - t0) + " ms");
		} else {
			say("no Bluetooth HAL (neither AIDL nor HIDL): no controller");
		}
		if (status == GSI_BT_HAL_FAILED) {
			/* (its controller may be on, its firmware half loaded: nobody else will switch it off) */
			hal.close();
		}
		hello(status, status == GSI_BT_OK ? hal.version() : 0);

		if (testing) {
			if (status != GSI_BT_OK) {
				System.exit(1);
			}
			final byte[][] commands = { { 0x03, 0x0c, 0 }, { 0x01, 0x10, 0 }, { 0x09, 0x10, 0 } };
			for (byte[] c : commands) {
				hal.send(H4_COMMAND, c, 0, c.length);
				SystemClock.sleep(200);
			}
			final boolean all = answered.await(5, TimeUnit.SECONDS);
			hal.close();
			say(all ? "the controller answered" : "the controller did not answer all three");
			System.exit(all ? 0 : 1);
		}
		if (status != GSI_BT_OK) {
			/* (nothing to carry: kept until darwin-launcher goes, so that the kernel does not see an end it would report) */
			while (in.read(new byte[16]) > 0) {
			}
			return;
		}

		final byte[] buf = new byte[GSI_BT_PACKET_MOST];
		for (;;) {
			final int n = in.read(buf);
			if (n <= 0) {
				break;
			}
			if (n < 2) {
				continue;
			}
			fromKernel++;
			if (!hal.send(buf[0] & 0xff, buf, 1, n - 1) && refused++ < 4) {
				say("a packet of type " + (buf[0] & 0xff) + " and " + (n - 1) + " bytes not taken by the HAL");
			}
		}
		hal.close();
		say("darwin-launcher is gone: the HAL closed (" + fromKernel + " packets to the controller, " + toKernel + " from it)");
		System.exit(0);
	}
}
