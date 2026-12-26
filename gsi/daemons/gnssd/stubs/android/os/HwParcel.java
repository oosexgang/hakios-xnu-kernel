package android.os;

import java.util.ArrayList;

/* (compile-time stand-in for the framework's hidden class; not in the dex) */
public class HwParcel {
	public static final int STATUS_SUCCESS = 0;

	public HwParcel() { throw new RuntimeException("stub"); }
	public final void writeInterfaceToken(String interfaceName) { throw new RuntimeException("stub"); }
	public final void writeBool(boolean val) { throw new RuntimeException("stub"); }
	public final void writeInt8(byte val) { throw new RuntimeException("stub"); }
	public final void writeInt32(int val) { throw new RuntimeException("stub"); }
	public final void writeInt64(long val) { throw new RuntimeException("stub"); }
	public final void writeFloat(float val) { throw new RuntimeException("stub"); }
	public final void writeDouble(double val) { throw new RuntimeException("stub"); }
	public final void writeString(String val) { throw new RuntimeException("stub"); }
	public final void writeStringVector(ArrayList<String> val) { throw new RuntimeException("stub"); }
	public final void writeStrongBinder(IHwBinder binder) { throw new RuntimeException("stub"); }
	public final void writeInt8Vector(ArrayList<Byte> val) { throw new RuntimeException("stub"); }
	public final void enforceInterface(String interfaceName) { throw new RuntimeException("stub"); }
	public final boolean readBool() { throw new RuntimeException("stub"); }
	public final int readInt32() { throw new RuntimeException("stub"); }
	public final long readInt64() { throw new RuntimeException("stub"); }
	public final IHwBinder readStrongBinder() { throw new RuntimeException("stub"); }
	public final ArrayList<Byte> readInt8Vector() { throw new RuntimeException("stub"); }
	public final HwBlob readBuffer(long expectedSize) { throw new RuntimeException("stub"); }
	public final HwBlob readEmbeddedBuffer(long expectedSize, long parentHandle, long offset, boolean nullable) { throw new RuntimeException("stub"); }
	public final void writeBuffer(HwBlob blob) { throw new RuntimeException("stub"); }
	public final void writeStatus(int status) { throw new RuntimeException("stub"); }
	public final void verifySuccess() { throw new RuntimeException("stub"); }
	public final void releaseTemporaryStorage() { throw new RuntimeException("stub"); }
	public final void release() { throw new RuntimeException("stub"); }
	public final void send() { throw new RuntimeException("stub"); }
}
